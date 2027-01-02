#include "CursorPortalOverlay.h"
#include "EdgeGlowPreview.h"
#include "HidKeyMap.h"
#include "InputServiceProtocol.h"
#include "LocalSeamWarp.h"
#include "PeerLayout.h"
#include "PeerProtocol.h"
#include "RustKvmBatch.h"
#include "SoftKvmEngine.h"
#include "SoftKvmProtocol.h"
#include "SystemDisplay.h"
#include "VolumeKeyPolicy.h"
#include "WinDragSessionMonitor.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <cstdint>
#include <iostream>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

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
#define EXPECT_EQ(a, b) do { if (!((a) == (b))) { Fail(#a " == " #b, __LINE__); return; } } while (0)
#define EXPECT_NEAR(a, b, eps) do { if (std::fabs((a) - (b)) > (eps)) { Fail(#a " ~= " #b, __LINE__); return; } } while (0)

    void RunTest(char const* name, void (*fn)())
    {
        int before = g_failed;
        fn();
        if (g_failed == before)
        {
            ++g_passed;
            std::cout << "  ✓ " << name << "\n";
        }
        else
        {
            std::cout << "  ✗ " << name << "\n";
        }
    }

    // 1. PeerProtocol::PeerMessageType 0x30..0x34 字节对齐检查
    void TestPeerMessageTypesAligned()
    {
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::KvmCrossEnter), 0x30u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::KvmCrossLeave), 0x31u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::KvmInputBatch), 0x32u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::KvmKeyUpSweep), 0x33u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::KvmControlSync), 0x34u);
    }

    // 2. HidKeyMap 全量 ~115 键双向往返 + 8 修饰键 + swapCmdCtrl 校验
    void TestHidKeyMapFullBidirectionalRoundTrip()
    {
        EXPECT_TRUE(SoftKvm::kHidKeyTable.size() >= 115u);

        // 所有 HID Usage ID 必须唯一，且每一条记录都能 HidToWin32 <-> Win32ToHid 精确往返
        std::set<uint16_t> seenHid;
        for (auto const& entry : SoftKvm::kHidKeyTable)
        {
            EXPECT_TRUE(seenHid.insert(entry.hidUsage).second);

            auto win = SoftKvm::HidToWin32(entry.hidUsage);
            EXPECT_TRUE(win.has_value());
            EXPECT_EQ(win->scanCode, entry.scanCode);
            EXPECT_EQ(win->extended, entry.extended);
            EXPECT_EQ(win->vk, entry.vk);

            auto back = SoftKvm::Win32ToHid(win->scanCode, win->extended, win->vk);
            EXPECT_TRUE(back.has_value());
            EXPECT_EQ(*back, entry.hidUsage);
        }

        // 重点核验导航键 extended = true 与小键盘 extended = false 区分
        auto ins = SoftKvm::HidToWin32(0x0049);
        auto kp0 = SoftKvm::HidToWin32(0x0062);
        EXPECT_TRUE(ins && kp0);
        EXPECT_EQ(ins->scanCode, 0x52u);
        EXPECT_TRUE(ins->extended);
        EXPECT_EQ(kp0->scanCode, 0x52u);
        EXPECT_TRUE(!kp0->extended);
        EXPECT_EQ(*SoftKvm::Win32ToHid(0x52, true, 0), 0x0049u);
        EXPECT_EQ(*SoftKvm::Win32ToHid(0x52, false, 0), 0x0062u);

        // 核验 Pause (0x48) 与 NumLock (0x53)
        EXPECT_EQ(*SoftKvm::Win32ToHid(0x45, false, 0x13), 0x0048u);
        EXPECT_EQ(*SoftKvm::Win32ToHid(0x45, true, 0x90), 0x0053u);

        // 核验全部 8 个左右修饰键 0xE0..0xE7 精确扫描码与 extended 标志
        EXPECT_EQ(*SoftKvm::HidToWin32(0xE0), (SoftKvm::Win32KeySpec{ 0x1D, false, 0xA2 })); // LCtrl
        EXPECT_EQ(*SoftKvm::HidToWin32(0xE1), (SoftKvm::Win32KeySpec{ 0x2A, false, 0xA0 })); // LShift
        EXPECT_EQ(*SoftKvm::HidToWin32(0xE2), (SoftKvm::Win32KeySpec{ 0x38, false, 0xA4 })); // LAlt
        EXPECT_EQ(*SoftKvm::HidToWin32(0xE3), (SoftKvm::Win32KeySpec{ 0x5B, true,  0x5B })); // LWin
        EXPECT_EQ(*SoftKvm::HidToWin32(0xE4), (SoftKvm::Win32KeySpec{ 0x1D, true,  0xA3 })); // RCtrl
        EXPECT_EQ(*SoftKvm::HidToWin32(0xE5), (SoftKvm::Win32KeySpec{ 0x36, false, 0xA1 })); // RShift
        EXPECT_EQ(*SoftKvm::HidToWin32(0xE6), (SoftKvm::Win32KeySpec{ 0x38, true,  0xA5 })); // RAlt
        EXPECT_EQ(*SoftKvm::HidToWin32(0xE7), (SoftKvm::Win32KeySpec{ 0x5C, true,  0x5C })); // RWin

        // RightShift 带 LLKHF_EXTENDED 时也应稳定映射到 0xE5
        EXPECT_EQ(*SoftKvm::Win32ToHid(0x36, true, 0xA1), 0x00E5u);

        // Option <-> Win (0xE2/0xE6 <-> 0xE3/0xE7) & Cmd <-> Alt 固定对称转换，Ctrl (0xE0/0xE4) 保持不变
        EXPECT_EQ(SoftKvm::ApplyCrossOsModifierMap(0xE2), 0x00E3u); // Option -> Win
        EXPECT_EQ(SoftKvm::ApplyCrossOsModifierMap(0xE3), 0x00E2u); // Cmd -> Alt
        EXPECT_EQ(SoftKvm::ApplyCrossOsModifierMap(0xE6), 0x00E7u); // ROption -> RWin
        EXPECT_EQ(SoftKvm::ApplyCrossOsModifierMap(0xE7), 0x00E6u); // RCmd -> RAlt
        EXPECT_EQ(SoftKvm::ApplyCrossOsModifierMap(0xE0), 0x00E0u); // LCtrl unchanged
        EXPECT_EQ(SoftKvm::ApplyCrossOsModifierMap(0xE4), 0x00E4u); // RCtrl unchanged
        EXPECT_EQ(SoftKvm::ApplySwapCmdCtrl(0xE3, true), 0x00E2u);
        EXPECT_EQ(SoftKvm::ApplySwapCmdCtrl(0xE2, true), 0x00E3u);
        EXPECT_EQ(SoftKvm::ApplySwapCmdCtrl(0xE0, true), 0x00E0u);
        EXPECT_EQ(SoftKvm::ApplySwapCmdCtrl(0xE1, true), 0x00E1u);
        EXPECT_EQ(SoftKvm::ApplySwapCmdCtrl(0xE3, false), 0x00E3u);
        EXPECT_EQ(SoftKvm::ApplySwapCmdCtrl(0x04, true), 0x0004u);
    }

    // 3. 0x32 KvmInputBatch 8B 头 + N*12B 大端二进制精确字节级校验 + JSON 0x30/0x31/0x33/0x34 往返
    void TestBinaryBatchAndJsonCodecs()
    {
        SoftKvm::KvmInputBatch batch{};
        batch.sessionId = 0x0000002Au; // 42
        batch.batchFlags = SoftKvm::kBatchFlagSwapCmdCtrl | SoftKvm::kBatchFlagCrossingArmedOnRemote; // 0x0006
        batch.events.push_back(SoftKvm::KvmInputRecord::MakeMouseMove(-15, 27));
        batch.events.push_back(SoftKvm::KvmInputRecord::MakeMouseButton(SoftKvm::MouseButtonCode::Back, true));
        batch.events.push_back(SoftKvm::KvmInputRecord::MakeMouseWheel(-60, 120, true));
        batch.events.push_back(SoftKvm::KvmInputRecord::MakeKeyEvent(0x0004, true, true)); // 'A' down+repeat

        auto encoded = SoftKvm::EncodeKvmInputBatch(batch);
        EXPECT_TRUE(encoded.has_value());
        EXPECT_EQ(encoded->size(), 8u + 4u * 12u);

        // 校验大端 8B 帧头精确字节
        EXPECT_EQ((*encoded)[0], 0x00u);
        EXPECT_EQ((*encoded)[1], 0x00u);
        EXPECT_EQ((*encoded)[2], 0x00u);
        EXPECT_EQ((*encoded)[3], 0x2Au);
        EXPECT_EQ((*encoded)[4], 0x00u);
        EXPECT_EQ((*encoded)[5], 0x04u);
        EXPECT_EQ((*encoded)[6], 0x00u);
        EXPECT_EQ((*encoded)[7], 0x06u);

        // 校验第一条 MouseMoveRelative(-15, 27) 12B 精确大端布局
        EXPECT_EQ((*encoded)[8], 1u);
        EXPECT_EQ((*encoded)[9], 0u);
        EXPECT_EQ((*encoded)[10], 0u);
        EXPECT_EQ((*encoded)[11], 0u);
        // -15 == 0xFFFFFFF1
        EXPECT_EQ((*encoded)[12], 0xFFu);
        EXPECT_EQ((*encoded)[13], 0xFFu);
        EXPECT_EQ((*encoded)[14], 0xFFu);
        EXPECT_EQ((*encoded)[15], 0xF1u);
        // 27 == 0x0000001B
        EXPECT_EQ((*encoded)[16], 0x00u);
        EXPECT_EQ((*encoded)[17], 0x00u);
        EXPECT_EQ((*encoded)[18], 0x00u);
        EXPECT_EQ((*encoded)[19], 0x1Bu);

        auto decoded = SoftKvm::DecodeKvmInputBatch(encoded->data(), encoded->size());
        EXPECT_TRUE(decoded.has_value());
        EXPECT_EQ(*decoded, batch);
        EXPECT_TRUE(decoded->SwapCmdCtrl());
        EXPECT_TRUE(decoded->CrossingArmedOnRemote());
        EXPECT_TRUE(!decoded->IsKeepalive());

        // 空事件 0-event keepalive 合法
        SoftKvm::KvmInputBatch keepalive{};
        keepalive.sessionId = 99;
        keepalive.batchFlags = SoftKvm::kBatchFlagKeepalive;
        auto kaBytes = SoftKvm::EncodeKvmInputBatch(keepalive);
        EXPECT_TRUE(kaBytes.has_value() && kaBytes->size() == 8u);
        auto kaDec = SoftKvm::DecodeKvmInputBatch(kaBytes->data(), kaBytes->size());
        EXPECT_TRUE(kaDec.has_value() && kaDec->IsKeepalive() && kaDec->events.empty());

        // 截断帧与超限 eventCount 必须拒绝
        EXPECT_TRUE(!SoftKvm::DecodeKvmInputBatch(encoded->data(), encoded->size() - 1).has_value());
        std::vector<uint8_t> badCount = *kaBytes;
        badCount[4] = 0x00;
        badCount[5] = 129;
        EXPECT_TRUE(!SoftKvm::DecodeKvmInputBatch(badCount.data(), badCount.size()).has_value());

        // JSON 0x30 / 0x31 / 0x33 / 0x34 往返
        SoftKvm::KvmCrossEnterMessage enter{};
        enter.sessionId = 42; enter.fromHostId = "win-host"; enter.targetDisplayKey = "mac-disp-1";
        enter.entryX = 2.0; enter.entryY = 842.5; enter.swapCmdCtrl = true; enter.tsMs = 1765757000000LL;
        auto enterDec = SoftKvm::ParseKvmCrossEnter(SoftKvm::SerializeKvmCrossEnter(enter));
        EXPECT_TRUE(enterDec.has_value() && *enterDec == enter);

        SoftKvm::KvmCrossLeaveMessage leave{};
        leave.sessionId = 42; leave.returnDisplayKey = "win-disp-1"; leave.returnX = 2557.0; leave.returnY = 612.0; leave.reason = "edge_return";
        auto leaveDec = SoftKvm::ParseKvmCrossLeave(SoftKvm::SerializeKvmCrossLeave(leave));
        EXPECT_TRUE(leaveDec.has_value() && *leaveDec == leave);

        SoftKvm::KvmKeyUpSweepMessage sweep{ 42, "transition" };
        auto sweepDec = SoftKvm::ParseKvmKeyUpSweep(SoftKvm::SerializeKvmKeyUpSweep(sweep));
        EXPECT_TRUE(sweepDec.has_value() && *sweepDec == sweep);

        SoftKvm::KvmControlSyncMessage sync{};
        sync.sessionId = 42; sync.action = "emergency_reclaim";
        auto syncDec = SoftKvm::ParseKvmControlSync(SoftKvm::SerializeKvmControlSync(sync));
        EXPECT_TRUE(syncDec.has_value() && *syncDec == sync);
    }

    void TestIncomingWheelDirections()
    {
        using namespace SoftKvm;
        auto old = ParseSoftKvmConfigJson(R"({"enabled":true})");
        EXPECT_TRUE(old && !old->wheelReverse && !old->trackpadReverse);
        for (bool wheelReverse : { false, true })
        {
            for (bool trackpadReverse : { false, true })
            {
                SoftKvmConfig config{};
                config.wheelReverse = wheelReverse;
                config.trackpadReverse = trackpadReverse;
                auto parsed = ParseSoftKvmConfigJson(SerializeSoftKvmConfigJson(config));
                EXPECT_TRUE(parsed && *parsed == config);
                WheelAccumulator discrete(120), continuous(30);
                auto wheel = discrete.Accumulate(-120, 120, 10, parsed->ShouldReverseIncomingWheel(false, false));
                auto pad = continuous.Accumulate(30, -30, 10, parsed->ShouldReverseIncomingWheel(true, false));
                EXPECT_EQ(wheel.horizontal, -120);
                EXPECT_EQ(wheel.vertical, wheelReverse ? -120 : 120);
                EXPECT_EQ(pad.horizontal, 30);
                EXPECT_EQ(pad.vertical, trackpadReverse ? 30 : -30);
                EXPECT_TRUE(!parsed->ShouldReverseIncomingWheel(false, true));
                EXPECT_TRUE(!parsed->ShouldReverseIncomingWheel(true, true));
            }
        }
        // Changing the vertical direction clears only that axis's partial notch.
        WheelAccumulator acc(120);
        acc.Accumulate(90, 90, 1, false);
        auto first = acc.Accumulate(30, -30, 2, true);
        EXPECT_EQ(first.horizontal, 120);
        EXPECT_EQ(first.vertical, 0);
        EXPECT_EQ(acc.Accumulate(0, -90, 3, true).vertical, 120);
        EXPECT_EQ(WheelAccumulator().Accumulate(0, INT32_MIN, 1, true).vertical, INT32_MAX);
    }

    void TestCrossedWheelRelayAndNativeBatch()
    {
        namespace IS = MiDisplay::InputService;
        using SoftKvm::KvmInputRecord;
        IS::ControllerHookPolicyEngine hook;
        IS::UpdateCapturePolicyPayload policy{};
        policy.mode = IS::CaptureMode::CrossedToPeer;
        policy.hookRelayEnabled = true;
        hook.ApplyPolicy(policy);

        IS::HookEventBatchPayload captured{};
        for (auto [dx, dy] : { std::pair{0, 30}, {0, 90}, {0, -120}, {30, 0} })
        {
            IS::RawMouseInput in{};
            in.kind = IS::HookEventKind::MouseWheel;
            in.dx = dx;
            in.dy = dy;
            in.timestampMs = 1000 + captured.eventCount * 100; // service microsecond timestamps
            auto const decision = hook.OnMouse(in);
            EXPECT_TRUE(decision.consume && decision.emitEvent);
            EXPECT_EQ(decision.event.kind, IS::HookEventKind::MouseWheel);
            EXPECT_EQ(decision.event.dx, dx);
            EXPECT_EQ(decision.event.dy, dy);
            captured.events[captured.eventCount++] = decision.event;
        }
        std::vector<uint8_t> bytes;
        IS::HookEventBatchPayload relayed{};
        EXPECT_TRUE(IS::EncodeHookEventBatch(captured, bytes));
        EXPECT_TRUE(IS::DecodeHookEventBatch(bytes, relayed));
        EXPECT_EQ(relayed, captured);

        SoftKvm::KvmInputBatch batch{};
        batch.sessionId = 42;
        batch.batchFlags = SoftKvm::kBatchFlagHasTimingTrailer | SoftKvm::kBatchFlagMotionLeaseClaim
            | SoftKvm::kBatchFlagSenderClockSynced;
        batch.timingTrailer = SoftKvm::KvmInputBatchTimingTrailer{ 1000, 1000, 7, {} };
        for (uint32_t i = 0; i < relayed.eventCount; ++i)
        {
            auto const& ev = relayed.events[i];
            if (!batch.events.empty() && batch.events.back().TryMergeDiscreteWheel(ev.dx, ev.dy)) continue;
            batch.events.push_back(KvmInputRecord::MakeMouseWheel(ev.dx, ev.dy, false));
            batch.timingTrailer->relOffsetUs.push_back(static_cast<uint32_t>(ev.timestampMs - 1000));
        }

        // 与 macOS 的原生 v2 解码样本配对。Y+120、Y-120、X+30 应分别保留首个事件时间。
        std::vector<uint8_t> const expected{
            0,0,0,42, 0,3,0,0x38,
            3,0,0,0, 0,0,0,0, 0,0,0,120,
            3,0,0,0, 0,0,0,0, 0xff,0xff,0xff,0x88,
            3,0,0,0, 0,0,0,30, 0,0,0,0,
            0,0,0,0,0,0,3,0xe8, 0,0,0,0,0,0,3,0xe8, 0,0,0,7,
            0,0,0,0, 0,0,0,200, 0,0,1,44
        };
        auto const encoded = SoftKvm::EncodeKvmInputBatch(batch);
        EXPECT_EQ(encoded, expected);
        EXPECT_EQ(SoftKvm::DecodeNativeBatchWithRust(encoded->data(), encoded->size()), batch);

        auto left = KvmInputRecord::MakeMouseWheel(-60, 0, false);
        EXPECT_TRUE(left.TryMergeDiscreteWheel(-60, 0));
        EXPECT_TRUE(!left.TryMergeDiscreteWheel(120, 0));
        EXPECT_TRUE(!left.TryMergeDiscreteWheel(0, -30));
        EXPECT_EQ(left.valX, -120);
        EXPECT_TRUE(!KvmInputRecord::MakeMouseMove(0, 10).TryMergeDiscreteWheel(0, 10));
        EXPECT_TRUE(!KvmInputRecord::MakeMouseWheel(0, 10, true).TryMergeDiscreteWheel(0, 10));
        EXPECT_TRUE(!KvmInputRecord::MakeMouseWheel(0, INT32_MAX, false).TryMergeDiscreteWheel(0, 1));
        EXPECT_TRUE(!KvmInputRecord::MakeMouseWheel(INT32_MIN, 0, false).TryMergeDiscreteWheel(-1, 0));
    }

    // 4. Hold-to-Cross 确定性状态机（横屏 Mac 597×336mm <-> 竖屏 Win 336×597mm）
    void TestHoldToCrossStateMachineLandscapeMacPortraitWin()
    {
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-disp-1";
        macDisp.name = "Mac Landscape";
        macDisp.isActive = true;
        macDisp.boundsX = 0.0;
        macDisp.boundsY = 0.0;
        macDisp.boundsW = 2560.0;
        macDisp.boundsH = 1440.0;
        macDisp.orientedWidthMm = 597.0;
        macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-disp-1";
        winDisp.name = "Win Portrait";
        winDisp.isActive = true;
        winDisp.boundsX = 0.0;
        winDisp.boundsY = 0.0;
        winDisp.boundsW = 2160.0;
        winDisp.boundsH = 3840.0;
        winDisp.orientedWidthMm = 336.0;
        winDisp.orientedHeightMm = 597.0;

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host";
        winTopo.activeDisplayCount = 1;
        winTopo.displays = { winDisp };

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host";
        macTopo.activeDisplayCount = 1;
        macTopo.displays = { macDisp };

        // Mac 为 anchor，Win 在 Mac 右侧，垂直居中对齐：offsetMm = (336 - 597) / 2 = -130.5mm
        PeerProtocol::SharedPeerLayout layout = PeerLayout::MakeDefaultLayout("mac-host", macDisp, "win-host", winDisp, 1000);
        EXPECT_NEAR(layout.adjacency.offsetMm, -130.5, 0.01);

        // Windows 侧状态机（Win 为 layout.peerHostId -> 本地退出边自动解析为 Left）
        SoftKvm::SoftKvmStateMachine winSm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.swapCmdCtrl = true;
        cfg.role = SoftKvm::KvmRole::Controller;
        winSm.Configure(cfg, "win-host");
        winSm.UpdateContext(true, winTopo, macTopo, layout);

        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(winSm.Geometry().valid);
        EXPECT_EQ(winSm.Geometry().localExitEdge, PeerLayout::AdjacencyEdge::Left);

        // (a) Locked 状态下贴左边缘绝不跨屏（0% 误触）
        auto lockedMove = winSm.OnLocalCursorAt(0.0, 1920.0, -5, 0, 1000);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(!lockedMove.sendCrossEnter.has_value());

        // (b) 按 Toggle 开启跨屏通道 -> ArmedLocal，生成 0x34 crossing_mode_sync(true)
        auto armed = winSm.ToggleCrossingMode(1010);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(winSm.IsCrossingToggleActive());
        EXPECT_TRUE(armed.sendControlSync.has_value());
        EXPECT_EQ(armed.sendControlSync->action, std::string("crossing_mode_sync"));
        EXPECT_TRUE(armed.sendControlSync->crossingActive.has_value() && *armed.sendControlSync->crossingActive);
        EXPECT_TRUE(armed.updatePortalVisual.has_value());
        EXPECT_EQ(armed.updatePortalVisual->mode, SoftKvm::PortalVisualMode::ArmedJade);
        EXPECT_TRUE(armed.updatePortalVisual->showEdgeSeam);
        EXPECT_EQ(armed.updatePortalVisual->seamEdge, PeerLayout::AdjacencyEdge::Left);

        // 重叠边缝外（竖屏最顶部 y=50，处于 Mac 物理高度之上）不跨屏
        auto outOfSeam = winSm.OnLocalCursorAt(0.0, 50.0, -5, 0, 1020);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(!outOfSeam.sendCrossEnter.has_value());

        // 重叠边缝正中（竖屏 y=1920 -> 物理 298.5mm -> Mac p_mm = 298.5 - 130.5 = 168mm -> Mac y = 720）
        auto entered = winSm.OnLocalCursorAt(0.0, 1920.0, -4, 0, 1030, 1030);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(entered.setLocalCursorLocked.has_value() && *entered.setLocalCursorLocked);
        EXPECT_TRUE(entered.sendCrossEnter.has_value());
        EXPECT_EQ(entered.sendCrossEnter->targetDisplayKey, "mac-disp-1");
        // 从 Win 左边跨入 Mac 右边：entryX 内缩 6 单位 -> 2560 - 1 - 6 = 2553.0
        EXPECT_NEAR(entered.sendCrossEnter->entryX, 2553.0, 0.5);
        EXPECT_NEAR(entered.sendCrossEnter->entryY, 720.0, 1.5);
        EXPECT_TRUE(winSm.IsCrossingToggleActive());
        EXPECT_TRUE(winSm.CrossingArmedOnRemote());
        EXPECT_TRUE(!entered.notifyCrossing.has_value());

        // 跨屏中切换 Cursor Lock -> 保持 PooledRemoteFocus (CrossedToPeer)，光标锁定在当前屏不拉回，接缝冻结！
        auto lockOnPeer = winSm.ToggleCursorLock(1050);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(winSm.IsCrossingToggleActive());
        EXPECT_TRUE(!winSm.CrossingArmedOnRemote());
        EXPECT_TRUE(winSm.IsCursorLockedOnPeer());
        EXPECT_TRUE(!lockOnPeer.setLocalCursorLocked.has_value());
        EXPECT_TRUE(lockOnPeer.sendControlSync.has_value());
        EXPECT_TRUE(lockOnPeer.sendControlSync->cursorLockedOnPeer.value_or(false));

        // 再次切换 Cursor Lock -> 重新解锁共享边可自由推回
        auto unlockOnPeer = winSm.ToggleCursorLock(1080);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(winSm.IsCrossingToggleActive());
        EXPECT_TRUE(winSm.CrossingArmedOnRemote());
        EXPECT_TRUE(!winSm.IsCursorLockedOnPeer());

        // 收到对端 0x31 KvmCrossLeave（兼容返回）-> 钳位至 6.0 并直入 PooledLocalFocus (ArmedLocal) + 保持合体开启
        SoftKvm::KvmCrossLeaveMessage backMsg{};
        backMsg.sessionId = entered.sendCrossEnter->sessionId;
        backMsg.returnDisplayKey = "win-disp-1";
        backMsg.returnX = 2.0;
        backMsg.returnY = 1920.0;
        backMsg.reason = "edge_return";
        auto left = winSm.OnRemoteCrossLeave(backMsg, 1090);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(winSm.IsCrossingToggleActive());
        EXPECT_TRUE(!left.notifyCrossing.has_value());
        EXPECT_TRUE(left.setLocalCursorLocked.has_value() && !(*left.setLocalCursorLocked));
        EXPECT_TRUE(left.warpLocalCursor.has_value());
        EXPECT_NEAR(left.warpLocalCursor->first, 6.0, 0.1);
        EXPECT_NEAR(left.warpLocalCursor->second, 1920.0, 0.1);

        // 返回后按 Toggle 关闭 -> 平滑退回 Locked
        auto offFx = winSm.ToggleCrossingMode(1100);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(!winSm.IsCrossingToggleActive());
        EXPECT_TRUE(offFx.sendControlSync.has_value());
        EXPECT_TRUE(!offFx.sendControlSync->crossingActive.value_or(true));

        // (c) 对端无活跃屏（peerTopology.activeDisplayCount == 0）-> 保持 Locked 并返回明确拒绝原因 NoActivePeerDisplay！
        PeerProtocol::PeerHostTopology darkMacTopo = macTopo;
        darkMacTopo.activeDisplayCount = 0;
        darkMacTopo.displays[0].isActive = false;
        winSm.UpdateContext(true, winTopo, darkMacTopo, layout);
        auto blocked = winSm.ToggleCrossingMode(2000);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(!winSm.IsCrossingToggleActive());
        EXPECT_EQ(blocked.toggleRejectReason, SoftKvm::ToggleRejectReason::NoActivePeerDisplay);
        auto blockedMove = winSm.OnLocalCursorAt(0.0, 1920.0, -10, 0, 2010);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(!blockedMove.sendCrossEnter.has_value());

        // (d) 对称合体入站场景：Mac 跨入 Win -> Win 进入 PooledLocalFocus，锁定态推左边缘不跨出，解锁态推左边缘发 0x30 跨回 Mac
        winSm.OnAbortOrDisconnect("reset");
        cfg.role = SoftKvm::KvmRole::Controlled;
        winSm.Configure(cfg, "win-host");
        winSm.UpdateContext(true, winTopo, macTopo, layout);
        SoftKvm::KvmCrossEnterMessage fromMac{};
        fromMac.sessionId = 77;
        fromMac.fromHostId = "mac-host";
        fromMac.targetDisplayKey = "win-disp-1";
        fromMac.entryX = 2.0;
        fromMac.entryY = 1920.0;
        fromMac.swapCmdCtrl = true;
        fromMac.tsMs = 3000;
        auto recvEnter = winSm.OnRemoteCrossEnter(fromMac, 3000);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(recvEnter.runLocalKeyUpSweep);
        EXPECT_TRUE(recvEnter.warpLocalCursor.has_value());
        EXPECT_NEAR(recvEnter.warpLocalCursor->first, 6.0, 0.1);

        // 未带 crossingArmedOnRemote（锁屏）时推左边缘不跨回
        SoftKvm::KvmInputBatch stayBatch{};
        stayBatch.sessionId = 77;
        stayBatch.batchFlags = SoftKvm::kBatchFlagSwapCmdCtrl;
        winSm.OnRemoteInputBatch(stayBatch, 3100);
        auto noRet = winSm.OnLocalCursorAt(0.0, 1920.0, -5, 0, 3110, 3110);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(!noRet.sendCrossEnter.has_value());

        // 带 crossingArmedOnRemote 时点亮返程光环与 2pt 边缝，推左边缘发 0x30 跨回 Mac + Key-Up Sweep
        SoftKvm::KvmInputBatch armBatch{};
        armBatch.sessionId = 77;
        armBatch.batchFlags = SoftKvm::kBatchFlagSwapCmdCtrl | SoftKvm::kBatchFlagCrossingArmedOnRemote;
        auto armedFx = winSm.OnRemoteInputBatch(armBatch, 3200);
        EXPECT_TRUE(armedFx.updatePortalVisual.has_value());
        EXPECT_EQ(armedFx.updatePortalVisual->mode, SoftKvm::PortalVisualMode::ArmedJade);

        auto retFx = winSm.OnLocalCursorAt(0.0, 1920.0, -5, 0, 3220, 3220);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_TRUE(retFx.runLocalKeyUpSweep);
        EXPECT_TRUE(retFx.sendCrossEnter.has_value());
        EXPECT_EQ(retFx.sendCrossEnter->targetDisplayKey, "mac-disp-1");
        EXPECT_NEAR(retFx.sendCrossEnter->entryX, 2553.0, 0.5);
        EXPECT_NEAR(retFx.sendCrossEnter->entryY, 720.0, 1.5);

        // (e) 入站合体 1500ms 看门狗超时自动退出 + Key-Up Sweep + 回发 0x34 emergency_reclaim 解锁对端
        winSm.OnAbortOrDisconnect("reset");
        winSm.OnRemoteCrossEnter(fromMac, 4000);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        auto wdOk = winSm.TickWatchdog(5500);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(!wdOk.runLocalKeyUpSweep);
        auto wdExpired = winSm.TickWatchdog(5501);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(wdExpired.runLocalKeyUpSweep);
        EXPECT_TRUE(wdExpired.sendControlSync.has_value());
        EXPECT_EQ(wdExpired.sendControlSync->sessionId, 77u);
        EXPECT_EQ(wdExpired.sendControlSync->action, "emergency_reclaim");

        // (f) 跨出态 3× Esc 紧急收回：解锁本地光标 + 发 0x33 Sweep + 发 0x34 emergency_reclaim + crossing_mode_sync(false)
        cfg.role = SoftKvm::KvmRole::Controller;
        winSm.Configure(cfg, "win-host");
        winSm.ToggleCrossingMode(5000);
        winSm.OnLocalCursorAt(0.0, 1920.0, -4, 0, 5010);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::CrossedToPeer);
        auto reclaimFx = winSm.OnEmergencyReclaim(5020);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(!winSm.IsCrossingToggleActive());
        EXPECT_TRUE(reclaimFx.setLocalCursorLocked.has_value() && !(*reclaimFx.setLocalCursorLocked));
        EXPECT_TRUE(reclaimFx.sendKeyUpSweep.has_value());
        EXPECT_TRUE(reclaimFx.sendControlSync.has_value());
        EXPECT_EQ(reclaimFx.sendControlSync->action, "emergency_reclaim");
        EXPECT_TRUE(reclaimFx.sendCrossingModeSync.has_value());
        EXPECT_EQ(reclaimFx.sendCrossingModeSync->action, std::string("crossing_mode_sync"));
        EXPECT_TRUE(!reclaimFx.sendCrossingModeSync->crossingActive.value_or(true));

        // (g) SoftKvmConfig JSON 持久化往返（自定义 Toggle 快捷键）
        SoftKvm::SoftKvmConfig customCfg{};
        customCfg.enabled = true;
        customCfg.toggleModMask = SoftKvm::kTriggerModCtrl | SoftKvm::kTriggerModAlt;
        customCfg.toggleVk = 0x20; // Space
        customCfg.swapCmdCtrl = false;
        customCfg.followFocusOnInputSwitch = true;
        auto parsedCfg = SoftKvm::ParseSoftKvmConfigJson(SoftKvm::SerializeSoftKvmConfigJson(customCfg));
        EXPECT_TRUE(parsedCfg.has_value() && *parsedCfg == customCfg);
    }

    // 5. 3× Esc (800ms) 紧急收回 + Toggle 快捷键匹配 + 热更新合并器 + 滚轮亚格累积器 + 1500ms 看门狗 + schtasks 安全转义
    void TestCoalescerWheelEscWatchdogAndSchtasks()
    {
        // 3× Esc 紧急收回（忽略 repeat；超过 800ms 不触发；800ms 内 3 次触发）
        SoftKvm::EmergencyEscDetector esc;
        EXPECT_TRUE(!esc.RecordEscPress(1000, false));
        EXPECT_TRUE(!esc.RecordEscPress(1100, true));  // repeat 忽略
        EXPECT_TRUE(!esc.RecordEscPress(1200, false));
        EXPECT_TRUE(!esc.RecordEscPress(1900, false)); // 1900 - 1000 = 900ms > 800ms
        EXPECT_TRUE(!esc.RecordEscPress(2100, false)); // 2100 - 1200 = 900ms > 800ms
        EXPECT_TRUE(esc.RecordEscPress(2400, false));  // [1900, 2100, 2400] -> 500ms <= 800ms!
        EXPECT_TRUE(!esc.RecordEscPress(2500, false)); // 触发后已重置

        // Toggle 快捷键匹配基础校验
        SoftKvm::SoftKvmConfig cfg{};
        EXPECT_EQ(cfg.toggleModMask, SoftKvm::kDefaultToggleModMask);
        EXPECT_EQ(cfg.toggleVk, SoftKvm::kDefaultToggleVk);
        EXPECT_TRUE(cfg.MatchesToggleHotkey(SoftKvm::kTriggerModCtrl | SoftKvm::kTriggerModAlt, 0x4Bu));
        EXPECT_TRUE(!cfg.MatchesToggleHotkey(SoftKvm::kTriggerModCtrl, 0x4Bu));
        EXPECT_TRUE(!cfg.MatchesToggleHotkey(SoftKvm::kTriggerModCtrl | SoftKvm::kTriggerModAlt, 0x4Cu));
        EXPECT_EQ(SoftKvm::FormatToggleHotkeyUtf8(cfg), std::string("Ctrl + Alt + K"));

        // 前沿即时鼠标增量合并器（支持动态窗口热更新）：首包 0ms 即发，窗口内高频位移累加至到期再吐出
        SoftKvm::MouseDeltaCoalescer coalescer(2500ULL);
        coalescer.AddDelta(3, -2, 10000);
        EXPECT_TRUE(coalescer.ShouldFlush(10000));
        auto lead = coalescer.Flush(10000);
        EXPECT_TRUE(lead.has_value());
        EXPECT_EQ(lead->first, 3);
        EXPECT_EQ(lead->second, -2);
        EXPECT_TRUE(!coalescer.HasPending());

        coalescer.AddDelta(5, 4, 11000);
        coalescer.AddDelta(2, -1, 12000);
        EXPECT_TRUE(!coalescer.ShouldFlush(12499));
        EXPECT_TRUE(coalescer.ShouldFlush(12500));
        auto flushed = coalescer.Flush(12500);
        EXPECT_TRUE(flushed.has_value());
        EXPECT_EQ(flushed->first, 7);
        EXPECT_EQ(flushed->second, 3);
        EXPECT_TRUE(!coalescer.HasPending());

        // WHEEL_DELTA (120) 亚格小数累积器（模拟触控板微小移动 ±30 累积，永不截断归零）
        SoftKvm::WheelAccumulator notchAcc(120, 1.0);
        auto s1 = notchAcc.Accumulate(0, 30, 100);
        auto s2 = notchAcc.Accumulate(0, 30, 110);
        auto s3 = notchAcc.Accumulate(0, 30, 120);
        auto s4 = notchAcc.Accumulate(0, 30, 130);
        EXPECT_EQ(s1.vertical, 0);
        EXPECT_EQ(s2.vertical, 0);
        EXPECT_EQ(s3.vertical, 0);
        EXPECT_EQ(s4.vertical, 120);
        EXPECT_NEAR(notchAcc.RemainderY(), 0.0, 1e-6);

        // 高精 1-unit 模式 + 小数缩放（0.4 * 3 = 1.2 -> 发射 1 保留 0.2）
        SoftKvm::WheelAccumulator fineAcc(1, 0.4);
        EXPECT_EQ(fineAcc.Accumulate(0, 1, 200).vertical, 0);
        EXPECT_EQ(fineAcc.Accumulate(0, 1, 210).vertical, 0);
        EXPECT_EQ(fineAcc.Accumulate(0, 1, 220).vertical, 1);

        // KeyUpSweepTracker + 1500ms 看门狗
        SoftKvm::KeyUpSweepTracker tracker;
        tracker.OnKeyEvent(0x0004, true, 5000);
        tracker.OnKeyEvent(0x00E0, true, 5020);
        tracker.OnMouseButtonEvent(SoftKvm::MouseButtonCode::Left, true, 5030);
        EXPECT_TRUE(!tracker.IsWatchdogExpired(6530, true));
        EXPECT_TRUE(tracker.IsWatchdogExpired(6531, true));
        auto drained = tracker.DrainAll();
        EXPECT_EQ(drained.hidKeys.size(), 2u);
        EXPECT_EQ(drained.mouseButtons.size(), 1u);
        EXPECT_TRUE(!tracker.HasPressedInputs());

        // schtasks 参数安全构造与注入拒绝
        auto okArgs = SoftKvm::BuildCreateElevatedTaskArgsUtf8("C:\\Program Files\\MiDisplay\\MiDisplay.exe");
        EXPECT_TRUE(okArgs.has_value());
        EXPECT_TRUE(okArgs->find("/TN \"MiDisplayElevated\"") != std::string::npos);
        EXPECT_TRUE(okArgs->find("/SC ONLOGON /RL HIGHEST /F") != std::string::npos);
        EXPECT_TRUE(okArgs->find("\\\"C:\\Program Files\\MiDisplay\\MiDisplay.exe\\\"") != std::string::npos);

        EXPECT_TRUE(!SoftKvm::BuildCreateElevatedTaskArgsUtf8("C:\\a.exe\" & calc.exe").has_value());
        EXPECT_TRUE(!SoftKvm::BuildCreateElevatedTaskArgsUtf8("C:\\a.exe\ncalc.exe").has_value());
        EXPECT_TRUE(!SoftKvm::BuildCreateElevatedTaskArgsUtf8("C:\\a.exe|whoami").has_value());
        EXPECT_TRUE(!SoftKvm::BuildCreateElevatedTaskArgsUtf8("").has_value());
    }

    // 6. Synergy v2 多屏 UnifiedWorkspaceLayout 跨主机多边缝 Soft KVM 测试
    void TestMultiScreenUnifiedWorkspaceSeams()
    {
        // 本地 Windows 有两块屏：内置屏 (0,0,1920x1080, 300x200mm) + 外接竖屏 (1920,0,1440x2560, 336x597mm)
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-1";
        winTopo.os = "windows";
        winTopo.activeDisplayCount = 2;

        PeerProtocol::PeerDisplayDescriptor wBuilt{};
        wBuilt.displayKey = "win-builtin";
        wBuilt.isActive = true; wBuilt.isBuiltin = true; wBuilt.isPrimary = true;
        wBuilt.boundsX = 0; wBuilt.boundsY = 0; wBuilt.boundsW = 1920; wBuilt.boundsH = 1080;
        wBuilt.orientedWidthMm = 300.0; wBuilt.orientedHeightMm = 200.0;

        PeerProtocol::PeerDisplayDescriptor wExt{};
        wExt.displayKey = "win-portrait";
        wExt.isActive = true; wExt.isBuiltin = false;
        wExt.boundsX = 1920; wExt.boundsY = 0; wExt.boundsW = 1440; wExt.boundsH = 2560;
        wExt.orientedWidthMm = 336.0; wExt.orientedHeightMm = 597.0;
        winTopo.displays = { wBuilt, wExt };

        // 对端 Mac 有两块屏：内置屏 (位于 Win 内置屏上方) + 外接横屏 (位于 Win 竖屏右侧)
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-1";
        macTopo.os = "macos";
        macTopo.activeDisplayCount = 2;

        PeerProtocol::PeerDisplayDescriptor mBuilt{};
        mBuilt.displayKey = "mac-builtin";
        mBuilt.isActive = true; mBuilt.isBuiltin = true;
        mBuilt.boundsX = 0; mBuilt.boundsY = 0; mBuilt.boundsW = 1512; mBuilt.boundsH = 982;
        mBuilt.orientedWidthMm = 300.0; mBuilt.orientedHeightMm = 200.0;

        PeerProtocol::PeerDisplayDescriptor mExt{};
        mExt.displayKey = "mac-landscape";
        mExt.isActive = true; mExt.isPrimary = true;
        mExt.boundsX = 1512; mExt.boundsY = 0; mExt.boundsW = 2560; mExt.boundsH = 1440;
        mExt.orientedWidthMm = 597.0; mExt.orientedHeightMm = 336.0;
        macTopo.displays = { mBuilt, mExt };

        PeerProtocol::UnifiedWorkspaceLayout unified{};
        unified.v = 2;
        unified.updatedAtMs = 1765757002000;
        unified.updatedByHostId = "win-1";
        unified.displays = {
            { "win-1", "windows", "Win", "win-builtin", "", 0, "Win Builtin", true, true, 0, 300.0, 200.0, 1920.0, 1080.0, 0.0, 0.0, "" },
            { "win-1", "windows", "Win", "win-portrait", "", 0, "Win Portrait", false, false, 90, 336.0, 597.0, 1440.0, 2560.0, 300.0, -200.0, "" },
            { "mac-1", "macos", "Mac", "mac-builtin", "", 0, "Mac Builtin", true, false, 0, 300.0, 200.0, 1512.0, 982.0, 0.0, -200.0, "" },
            { "mac-1", "macos", "Mac", "mac-landscape", "", 0, "Mac Landscape", false, true, 0, 597.0, 336.0, 2560.0, 1440.0, 636.0, -70.0, "" },
        };

        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.role = SoftKvm::KvmRole::Controller;
        sm.Configure(cfg, "win-1");
        sm.UpdateUnifiedContext(true, winTopo, macTopo, unified);
        // 至少解析出 2 条跨主机边缝：win-builtin 上缘 <-> mac-builtin 下缘，以及 win-portrait 右缘 <-> mac-landscape 左缘
        EXPECT_TRUE(sm.Geometries().size() >= 2u);

        // 开启 Toggle 跨屏并在 Win 竖屏右缘 (x = 1920 + 1440 - 1 = 3359, y = 1280) 向右推进 -> 精确跨入 mac-landscape！
        auto armFx = sm.ToggleCrossingMode(100);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
        (void)armFx;

        auto crossFx = sm.OnLocalCursorAt(3359.0, 1280.0, 5, 0, 2000);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(crossFx.sendCrossEnter.has_value());
        EXPECT_EQ(crossFx.sendCrossEnter->targetDisplayKey, "mac-landscape");
    }

    // 7. 方案 #3: 移除松手沿锁存实现连续跨屏，仅 emergency_reclaim / 3xEsc 保留防死循环锁存
    void TestContinuousCrossingAndAbortReleaseLatch()
    {
        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-1";
        winDisp.isActive = true;
        winDisp.boundsX = 0.0; winDisp.boundsY = 0.0;
        winDisp.boundsW = 1920.0; winDisp.boundsH = 1080.0;
        winDisp.orientedWidthMm = 597.0; winDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-1";
        macDisp.isActive = true;
        macDisp.boundsX = 0.0; macDisp.boundsY = 0.0;
        macDisp.boundsW = 2560.0; macDisp.boundsH = 1440.0;
        macDisp.orientedWidthMm = 597.0; macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host";
        winTopo.activeDisplayCount = 1;
        winTopo.displays = { winDisp };

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host";
        macTopo.activeDisplayCount = 1;
        macTopo.displays = { macDisp };

        auto layout = PeerLayout::MakeDefaultLayout("win-host", winDisp, "mac-host", macDisp, 1000);

        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.role = SoftKvm::KvmRole::Controller;
        sm.Configure(cfg, "win-host");
        sm.UpdateContext(true, winTopo, macTopo, layout);

        // 开启 Toggle 并跨出至 Mac -> CrossingArmedOnRemote 立刻为 true，落点 inset = 6.0
        sm.ToggleCrossingMode(100);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
        auto crossFx = sm.OnLocalCursorAt(1919.0, 540.0, 6, 0, 110, 110);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(crossFx.sendCrossEnter.has_value());
        EXPECT_NEAR(crossFx.sendCrossEnter->entryX, 6.0, 0.1);
        EXPECT_TRUE(sm.CrossingArmedOnRemote());
        EXPECT_TRUE(sm.IsCrossingToggleActive());

        // Toggle 保持开启期间收到对端 0x31 KvmCrossLeave -> 直入 ArmedLocal + 挂载防反弹门控
        SoftKvm::KvmCrossLeaveMessage leaveMsg{};
        leaveMsg.sessionId = crossFx.sendCrossEnter->sessionId;
        leaveMsg.returnDisplayKey = "win-1";
        leaveMsg.returnX = 1913.0;
        leaveMsg.returnY = 540.0;
        leaveMsg.reason = "edge_return";
        auto leaveFx = sm.OnRemoteCrossLeave(leaveMsg, 200);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(sm.IsCrossingToggleActive());
        EXPECT_EQ(sm.LastVisual().mode, SoftKvm::PortalVisualMode::ArmedJade);
        EXPECT_TRUE(leaveFx.setLocalCursorLocked.has_value() && !(*leaveFx.setLocalCursorLocked));
        EXPECT_TRUE(leaveFx.warpLocalCursor.has_value());
        EXPECT_NEAR(leaveFx.warpLocalCursor->first, 1913.0, 0.1);
        EXPECT_TRUE(sm.BounceGuard().active);

        // 按 Toggle 关闭 -> 平滑回到 Locked + Hidden
        sm.ToggleCrossingMode(250);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(!sm.IsCrossingToggleActive());
        EXPECT_EQ(sm.LastVisual().mode, SoftKvm::PortalVisualMode::Hidden);

        // 再次开启 Toggle 跨出，触发本地 3xEsc OnEmergencyReclaim -> 回到 Locked 并清空 toggleActive
        sm.ToggleCrossingMode(300);
        auto crossFx2 = sm.OnLocalCursorAt(1919.0, 540.0, 6, 0, 310, 310);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
        (void)crossFx2;
        auto abortFx = sm.OnEmergencyReclaim(320);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(!sm.IsCrossingToggleActive());
        EXPECT_TRUE(abortFx.sendControlSync.has_value());
        EXPECT_TRUE(abortFx.sendCrossingModeSync.has_value());

        // 再次按 Toggle 恢复 ArmedLocal
        auto rearmFx = sm.ToggleCrossingMode(400);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(sm.IsCrossingToggleActive());
        EXPECT_TRUE(rearmFx.updatePortalVisual.has_value());
        EXPECT_EQ(rearmFx.updatePortalVisual->mode, SoftKvm::PortalVisualMode::ArmedJade);
    }

    // 8. Wave 6 Fix 5: 三明治多屏布局内部同系统边缝单帧线段穿越（x = 1910 -> x = 1935 跨越 1920）
    void TestLineSegmentInternalSeamTraversal()
    {
        // [Win Screen 1: 0..1920, 0..1080] | [Mac: 0..2560, 0..1440] | [Win Screen 2: 1920..3840, 0..1080]
        PeerProtocol::PeerDisplayDescriptor w1{};
        w1.displayKey = "win-left";
        w1.isActive = true; w1.isPrimary = true;
        w1.boundsX = 0.0; w1.boundsY = 0.0; w1.boundsW = 1920.0; w1.boundsH = 1080.0;
        w1.orientedWidthMm = 597.0; w1.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor w2{};
        w2.displayKey = "win-right";
        w2.isActive = true;
        w2.boundsX = 1920.0; w2.boundsY = 0.0; w2.boundsW = 1920.0; w2.boundsH = 1080.0;
        w2.orientedWidthMm = 597.0; w2.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host";
        winTopo.os = "windows";
        winTopo.activeDisplayCount = 2;
        winTopo.displays = { w1, w2 };

        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-mid";
        macDisp.isActive = true; macDisp.isPrimary = true;
        macDisp.boundsX = 0.0; macDisp.boundsY = 0.0; macDisp.boundsW = 2560.0; macDisp.boundsH = 1440.0;
        macDisp.orientedWidthMm = 597.0; macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host";
        macTopo.os = "macos";
        macTopo.activeDisplayCount = 1;
        macTopo.displays = { macDisp };

        PeerProtocol::UnifiedWorkspaceLayout unified{};
        unified.v = 2;
        unified.updatedAtMs = 1765757005000;
        unified.updatedByHostId = "win-host";
        unified.displays = {
            { "win-host", "windows", "Win", "win-left",  "", 0, "Win Left",  false, true,  0, 597.0, 336.0, 1920.0, 1080.0,    0.0, 0.0, "" },
            { "mac-host", "macos",   "Mac", "mac-mid",   "", 0, "Mac Mid",   false, true,  0, 597.0, 336.0, 2560.0, 1440.0,  597.0, 0.0, "" },
            { "win-host", "windows", "Win", "win-right", "", 0, "Win Right", false, false, 0, 597.0, 336.0, 1920.0, 1080.0, 1194.0, 0.0, "" },
        };

        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.role = SoftKvm::KvmRole::Controller;
        sm.Configure(cfg, "win-host");
        sm.UpdateUnifiedContext(true, winTopo, macTopo, unified);
        EXPECT_EQ(sm.Geometries().size(), 2u);

        // (a) 从 Win Screen 1 (x=1910, y=500) 单帧跳过 1920 到达 (x=1935, y=525) -> 线性插值交点 y = 500 + (10/25)*25 = 510 -> Mac y = 510 * (1440/1080) = 680
        sm.ToggleCrossingMode(100);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);

        auto preMove = sm.OnLocalCursorAt(1910.0, 500.0, 5, 0, 110);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(!preMove.sendCrossEnter.has_value());

        auto crossRight = sm.OnLocalCursorAt(1935.0, 525.0, 25, 25, 120, 120);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(crossRight.sendCrossEnter.has_value());
        EXPECT_EQ(crossRight.sendCrossEnter->targetDisplayKey, "mac-mid");
        EXPECT_NEAR(crossRight.sendCrossEnter->entryX, 6.0, 0.5);
        EXPECT_NEAR(crossRight.sendCrossEnter->entryY, 680.0, 2.0);

        // 重置回 Locked 后测试反向穿越与防误触
        sm.OnAbortOrDisconnect("reset");
        sm.ToggleCrossingMode(210);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);

        // (b) 位于 Win Screen 2 左缘 (x=1920) 向右远离边缝 (1920 -> 1925) 绝不可误触发 Win Screen 1 的右缘！
        auto away1 = sm.OnLocalCursorAt(1920.0, 500.0, 0, 0, 220);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(!away1.sendCrossEnter.has_value());
        auto away2 = sm.OnLocalCursorAt(1925.0, 500.0, 5, 0, 230);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(!away2.sendCrossEnter.has_value());

        // (c) 从 Win Screen 2 (x=1930, y=500) 单帧向左跳过 1920 到达 (x=1905, y=525) -> 线性插值 y = 510 -> 从右缘进入 Mac (entryX = 2557)
        auto preLeft = sm.OnLocalCursorAt(1930.0, 500.0, 5, 0, 240);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(!preLeft.sendCrossEnter.has_value());

        auto crossLeft = sm.OnLocalCursorAt(1905.0, 525.0, -25, 25, 250, 250);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(crossLeft.sendCrossEnter.has_value());
        EXPECT_EQ(crossLeft.sendCrossEnter->targetDisplayKey, "mac-mid");
        EXPECT_NEAR(crossLeft.sendCrossEnter->entryX, 2553.0, 0.5);
        EXPECT_NEAR(crossLeft.sendCrossEnter->entryY, 680.0, 2.0);
    }

    // 9. Wave 6 Fix 1 (Contract Section 1): 双台独立 XMI27B3 (isSmartMonitor = true, serialNumber = 0) 拓扑放行跨屏
    void TestDualSmartMonitorXMI27B3TopologyCrossingAllowed()
    {
        PeerProtocol::PeerDisplayDescriptor winMi{};
        winMi.displayKey = "win-xmi27b3";
        winMi.name = "XMI27B3";
        winMi.pnpId = "XMI27B3";
        winMi.serialNumber = 0;
        winMi.isSmartMonitor = true;
        winMi.isActive = true;
        winMi.isPrimary = true;
        winMi.boundsX = 0.0; winMi.boundsY = 0.0;
        winMi.boundsW = 2560.0; winMi.boundsH = 1440.0;
        winMi.orientedWidthMm = 597.0; winMi.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor macMi{};
        macMi.displayKey = "mac-xmi27b3";
        macMi.name = "XMI27B3";
        macMi.pnpId = "XMI27B3";
        macMi.serialNumber = 0;
        macMi.isSmartMonitor = true;
        macMi.isActive = true;
        macMi.isPrimary = true;
        macMi.boundsX = 0.0; macMi.boundsY = 0.0;
        macMi.boundsW = 1440.0; macMi.boundsH = 2560.0;
        macMi.orientedWidthMm = 336.0; macMi.orientedHeightMm = 597.0;

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host";
        winTopo.os = "windows";
        winTopo.activeDisplayCount = 1;
        winTopo.displays = { winMi };

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host";
        macTopo.os = "macos";
        macTopo.activeDisplayCount = 1;
        macTopo.displays = { macMi };

        EXPECT_TRUE(SoftKvm::HasActivePeerDisplay(&macTopo));

        auto layout = PeerLayout::MakeDefaultLayout("mac-host", macMi, "win-host", winMi, 1000);
        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.role = SoftKvm::KvmRole::Controller;
        sm.Configure(cfg, "win-host");
        sm.UpdateContext(true, winTopo, macTopo, layout);

        auto armFx = sm.ToggleCrossingMode(100);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(armFx.updatePortalVisual.has_value());
        EXPECT_EQ(armFx.updatePortalVisual->mode, SoftKvm::PortalVisualMode::ArmedJade);

        auto crossFx = sm.OnLocalCursorAt(0.0, 720.0, -5, 0, 120);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(crossFx.sendCrossEnter.has_value());
        EXPECT_EQ(crossFx.sendCrossEnter->targetDisplayKey, "mac-xmi27b3");
    }

    // 10. 受控态持续 150ms 保活时本地按穿越快捷键 0ms 即时抢占武装 + 1.2s 闲置物理键鼠接管 + 三明治高矮屏全边覆盖
    void TestControlledByPeerPreemptionAndFullEdgeSandwich()
    {
        PeerProtocol::PeerDisplayDescriptor macVert{};
        macVert.displayKey = "mac-vert";
        macVert.isActive = true;
        macVert.boundsX = -1440.0; macVert.boundsY = -1013.0;
        macVert.boundsW = 1440.0; macVert.boundsH = 2560.0;
        macVert.orientedWidthMm = 340.2; macVert.orientedHeightMm = 599.3;

        PeerProtocol::PeerDisplayDescriptor macBuilt{};
        macBuilt.displayKey = "mac-built";
        macBuilt.isActive = true; macBuilt.isBuiltin = true; macBuilt.isPrimary = true;
        macBuilt.boundsX = 0.0; macBuilt.boundsY = 0.0;
        macBuilt.boundsW = 1512.0; macBuilt.boundsH = 982.0;
        macBuilt.orientedWidthMm = 301.2; macBuilt.orientedHeightMm = 195.6;

        PeerProtocol::PeerDisplayDescriptor winHoriz{};
        winHoriz.displayKey = "win-horiz";
        winHoriz.isActive = true; winHoriz.isPrimary = true;
        winHoriz.boundsX = 0.0; winHoriz.boundsY = 0.0;
        winHoriz.boundsW = 3840.0; winHoriz.boundsH = 2160.0;
        winHoriz.orientedWidthMm = 597.0; winHoriz.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host"; macTopo.os = "macos"; macTopo.activeDisplayCount = 2;
        macTopo.displays = { macBuilt, macVert };

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host"; winTopo.os = "windows"; winTopo.activeDisplayCount = 1;
        winTopo.displays = { winHoriz };

        PeerProtocol::UnifiedWorkspaceLayout unified{};
        unified.v = 2;
        unified.updatedAtMs = 9000;
        unified.updatedByHostId = "win-host";
        unified.displays = {
            { "mac-host", "macos", "Mac", "mac-built", "APPA04E", 1, "Built-in", true, true, 0, 301.2, 195.6, 1512.0, 982.0, 597.0, 0.0, "" },
            { "mac-host", "macos", "Mac", "mac-vert", "XMI27B3", 0, "Mi Vert", false, false, 90, 340.2, 599.3, 1440.0, 2560.0, -340.2, -201.8, "" },
            { "win-host", "windows", "Win", "win-horiz", "XMI27B3", 0, "Mi Horiz", false, true, 0, 597.0, 336.0, 3840.0, 2160.0, 0.0, -140.4, "" },
        };

        SoftKvm::SoftKvmStateMachine macSm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.role = SoftKvm::KvmRole::Controlled;
        macSm.Configure(cfg, "mac-host");
        macSm.UpdateUnifiedContext(true, macTopo, winTopo, unified);

        // 对端跨入本机并持续发空 keepalive -> Symmetric v2 进入 PooledLocalFocus
        SoftKvm::KvmCrossEnterMessage enter{};
        enter.sessionId = 51;
        enter.fromHostId = "win-host";
        enter.targetDisplayKey = "mac-vert";
        enter.entryX = -200.0;
        enter.entryY = 300.0;
        enter.swapCmdCtrl = true;
        enter.tsMs = 1000;
        macSm.OnRemoteCrossEnter(enter, 1000);
        SoftKvm::KvmInputBatch kaBatch{};
        kaBatch.sessionId = 51;
        kaBatch.batchFlags = SoftKvm::kBatchFlagKeepalive;
        macSm.OnRemoteInputBatch(kaBatch, 1150);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledLocalFocus);

        // 对等无主从：即使旧配置 role == Controlled，任一端按 Toggle OFF 均可直接关闭合体态回到 Locked
        auto toggleOffFx = macSm.ToggleCrossingMode(1160);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_EQ(toggleOffFx.toggleRejectReason, SoftKvm::ToggleRejectReason::None);
        EXPECT_TRUE(toggleOffFx.sendControlSync.has_value());
        EXPECT_TRUE(!toggleOffFx.sendControlSync->crossingActive.value_or(true));

        // 再次按 Toggle ON（无需切换角色！）直接重新进入 PooledLocalFocus
        auto preemptFx = macSm.ToggleCrossingMode(1170);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(preemptFx.updatePortalVisual.has_value());
        EXPECT_EQ(preemptFx.updatePortalVisual->mode, SoftKvm::PortalVisualMode::ArmedJade);

        // 严格物理重叠：竖屏下半悬垂非重叠区 Y = 850（超出 [-750.7, 684.6]）绝不触发虚假跨屏；
        // 物理重叠区内 Y = 200 从 -15 单帧跨过 x = 0 到 +12 -> 精准进入 win-horiz，不漏穿到 mac-built
        macSm.OnLocalCursorAt(-15.0, 850.0, 5, 0, 1170);
        auto deadZoneFx = macSm.OnLocalCursorAt(12.0, 850.0, 27, 0, 1175);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(!deadZoneFx.sendCrossEnter.has_value());

        macSm.SyncCursorAnchor(-15.0, 200.0);
        auto crossFx = macSm.OnLocalCursorAt(12.0, 200.0, 27, 0, 1180);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_TRUE(crossFx.sendCrossEnter.has_value());
        EXPECT_EQ(crossFx.sendCrossEnter->targetDisplayKey, "win-horiz");

        // 紧急 3×Esc 回退与清理
        auto emergFx = macSm.OnEmergencyReclaim(2000);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(emergFx.sendControlSync.has_value());
        EXPECT_EQ(emergFx.sendControlSync->action, "emergency_reclaim");
    }

    // 11. 双端状态失步强自愈：关闭态拒收 CrossEnter 与 Locked 态收到孤儿 0x32 自动回发 emergency_reclaim
    void TestDesyncSelfHealingOrphanBatchAndDisabledReject()
    {
        SoftKvm::SoftKvmStateMachine winSm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = false;
        winSm.Configure(cfg, "win-host");

        // (a) 受控端未开启时收到 0x30 CrossEnter -> 立即回发 emergency_reclaim 解锁对端
        SoftKvm::KvmCrossEnterMessage enter{};
        enter.sessionId = 91; enter.fromHostId = "mac-host"; enter.targetDisplayKey = "win-1";
        enter.entryX = 2.0; enter.entryY = 720.0; enter.swapCmdCtrl = true; enter.tsMs = 100;
        auto rejectFx = winSm.OnRemoteCrossEnter(enter, 100);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(rejectFx.sendControlSync.has_value());
        EXPECT_EQ(rejectFx.sendControlSync->sessionId, 91u);
        EXPECT_EQ(rejectFx.sendControlSync->action, "emergency_reclaim");

        // (b) 300ms 宽限期内在途尾包静默忽略，超出 300ms 后若仍收到孤儿 0x32 包则自动回发 emergency_reclaim
        cfg.enabled = true;
        winSm.Configure(cfg, "win-host");
        SoftKvm::KvmInputBatch b91{}; b91.sessionId = 91; b91.batchFlags = SoftKvm::kBatchFlagKeepalive;
        auto graceFx = winSm.OnRemoteInputBatch(b91, 250);
        EXPECT_TRUE(!graceFx.sendControlSync.has_value());

        SoftKvm::KvmInputBatch b92{}; b92.sessionId = 92; b92.batchFlags = SoftKvm::kBatchFlagKeepalive;
        auto orphanFx = winSm.OnRemoteInputBatch(b92, 450);
        EXPECT_TRUE(orphanFx.sendControlSync.has_value());
        EXPECT_EQ(orphanFx.sendControlSync->sessionId, 92u);
        EXPECT_EQ(orphanFx.sendControlSync->action, "emergency_reclaim");
    }

    // 12. 受控端无锁钩子线程注入队列：因果保序（Warp -> 连续位移合并 -> 按键）与退出会话瞬时清理（杜绝积压按键延迟慢放）
    void TestRemoteInjectQueueCoalescingAndSessionFencing()
    {
        SoftKvm::RemoteInjectQueue q;

        // 1) CrossEnter 绝对落点 Warp 严格排在后续相对位移前，且连续 3 条相对位移自动合并为 1 次 SendInput
        q.Enqueue({ SoftKvm::PendingInjectKind::WarpAbsolute, false, false, 0, 7, 2, 1080 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseMoveRelative, false, false, 0, 7, 15, -4 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseMoveRelative, false, true,  0, 7, 25, 10 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseMoveRelative, false, false, 0, 7, -5, 2 });
        // 中间夹杂按键时断开合并，严格保持「移动到位 -> 按下 Win 键 -> 再移动」顺序
        q.Enqueue({ SoftKvm::PendingInjectKind::KeyHid, true, false, 0x00E3, 7, 0, 0 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseMoveRelative, false, false, 0, 7, 8, 1 });

        EXPECT_EQ(q.Size(), 4u);
        auto ops = q.DrainAll();
        EXPECT_TRUE(q.Empty());
        EXPECT_EQ(ops[0].kind, SoftKvm::PendingInjectKind::WarpAbsolute);
        EXPECT_EQ(ops[0].x, 2);
        EXPECT_EQ(ops[0].y, 1080);

        EXPECT_EQ(ops[1].kind, SoftKvm::PendingInjectKind::MouseMoveRelative);
        EXPECT_EQ(ops[1].x, 35);
        EXPECT_EQ(ops[1].y, 8);
        EXPECT_TRUE(ops[1].checkReturnSeam);

        EXPECT_EQ(ops[2].kind, SoftKvm::PendingInjectKind::KeyHid);
        EXPECT_EQ(ops[2].code, 0x00E3u);
        EXPECT_TRUE(ops[2].down);

        EXPECT_EQ(ops[3].kind, SoftKvm::PendingInjectKind::MouseMoveRelative);
        EXPECT_EQ(ops[3].x, 8);

        // 1b) 连续多条高频滚轮事件自动合并为 1 次 SendInput(MOUSEEVENTF_WHEEL)，防止微包冲垮目标窗口 UI 队列
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseWheel, false, false, 0, 7, 0, 15 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseWheel, false, false, 0, 7, 0, 30 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseWheel, false, false, 0, 7, 0, 75 });
        EXPECT_EQ(q.Size(), 1u);
        auto wheelOps = q.DrainAll();
        EXPECT_EQ(wheelOps.size(), 1u);
        EXPECT_EQ(wheelOps[0].kind, SoftKvm::PendingInjectKind::MouseWheel);
        EXPECT_EQ(wheelOps[0].y, 120);

        q.Enqueue({ SoftKvm::PendingInjectKind::MouseWheel, false, false, 0, 7, 0, 120 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseWheel, false, false, 0, 7, 0, -120 });
        auto reversal = q.DrainAll();
        EXPECT_EQ(reversal.size(), 2u);
        EXPECT_EQ(reversal[0].y, 120);
        EXPECT_EQ(reversal[1].y, -120);

        // 1c) 连续拨动物理滚轮伴随鼠标 ±1px 微抖动产生 Move->Wheel->Move->Wheel 交错时，必须在未跨点击/按键栅栏前分别合并为 1 条 Move + 1 条 Wheel
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseMoveRelative, false, false, 0, 7, 1, 0 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseWheel, false, false, 0, 7, 0, -120 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseMoveRelative, false, true, 0, 7, -2, 1 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseWheel, false, false, 0, 7, 0, -240 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseButton, true, false, 1, 7, 0, 0 }); // 点击顺序栅栏
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseWheel, false, false, 0, 7, 0, -120 });
        auto interleaved = q.DrainAll();
        EXPECT_EQ(interleaved.size(), 4u);
        EXPECT_EQ(interleaved[0].kind, SoftKvm::PendingInjectKind::MouseMoveRelative);
        EXPECT_EQ(interleaved[0].x, -1);
        EXPECT_EQ(interleaved[0].y, 1);
        EXPECT_TRUE(interleaved[0].checkReturnSeam);
        EXPECT_EQ(interleaved[1].kind, SoftKvm::PendingInjectKind::MouseWheel);
        EXPECT_EQ(interleaved[1].y, -360);
        EXPECT_EQ(interleaved[2].kind, SoftKvm::PendingInjectKind::MouseButton);
        EXPECT_EQ(interleaved[3].kind, SoftKvm::PendingInjectKind::MouseWheel);
        EXPECT_EQ(interleaved[3].y, -120);

        // 2) 当会话 #7 退出时：所有排队未执行的旧会话按键（如连按 8 次 Win 键）必须瞬间清空，但 sessionId == 0 的粘键释放必须保留！
        for (int i = 0; i < 8; ++i)
        {
            q.Enqueue({ SoftKvm::PendingInjectKind::KeyHid, true, false, 0x00E3, 7, 0, 0 });
            q.Enqueue({ SoftKvm::PendingInjectKind::KeyHid, false, false, 0x00E3, 7, 0, 0 });
        }
        q.Enqueue({ SoftKvm::PendingInjectKind::KeyHid, false, false, 0x00E3, 0, 0, 0 }); // Sweep release
        q.PurgeStaleSessionOps(0);

        auto remaining = q.DrainAll();
        EXPECT_EQ(remaining.size(), 1u);
        EXPECT_EQ(remaining[0].sessionId, 0u);
        EXPECT_TRUE(!remaining[0].down);
    }

    // 13. SoftKvmConfig role 持久化往返与旧版 JSON 向后兼容（默认 Controlled / "" / 0）
    void TestRoleConfigJsonRoundTripAndBackwardCompat()
    {
        SoftKvm::SoftKvmConfig defaults{};
        EXPECT_EQ(defaults.role, SoftKvm::KvmRole::Controlled);
        EXPECT_TRUE(defaults.controllerHostId.empty());
        EXPECT_EQ(defaults.roleUpdatedAtMs, 0);

        SoftKvm::SoftKvmConfig cfg{};
        cfg.role = SoftKvm::KvmRole::Controller;
        cfg.controllerHostId = "win-host";
        cfg.roleUpdatedAtMs = 1765757002123LL;
        std::string json = SoftKvm::SerializeSoftKvmConfigJson(cfg);
        EXPECT_TRUE(json.find("\"controller\"") != std::string::npos);
        auto parsed = SoftKvm::ParseSoftKvmConfigJson(json);
        EXPECT_TRUE(parsed.has_value() && *parsed == cfg);

        // 旧版 SoftKvmJson（无 role 字段）安全回退为 Controlled / "" / 0
        auto legacy = SoftKvm::ParseSoftKvmConfigJson("{\"enabled\":true,\"triggerPreset\":0,\"swapCmdCtrl\":true}");
        EXPECT_TRUE(legacy.has_value());
        EXPECT_EQ(legacy->role, SoftKvm::KvmRole::Controlled);
        EXPECT_TRUE(legacy->controllerHostId.empty());
        EXPECT_EQ(legacy->roleUpdatedAtMs, 0);

        // 非法 role 字符串回退默认
        auto bad = SoftKvm::ParseSoftKvmConfigJson("{\"role\":\"banana\"}");
        EXPECT_TRUE(bad.has_value());
        EXPECT_EQ(bad->role, SoftKvm::KvmRole::Controlled);
        EXPECT_EQ(std::string(SoftKvm::KvmRoleToString(SoftKvm::KvmRole::Controlled)), "controlled");
        EXPECT_EQ(std::string(SoftKvm::KvmRoleToString(SoftKvm::KvmRole::Controller)), "controller");
    }

    // 14. 0x34 role_sync 编解码向后兼容：可选字段仅在非空/非 0 或 role_sync 时写入
    void TestRoleSyncControlSyncCodec()
    {
        SoftKvm::KvmControlSyncMessage legacy{};
        legacy.sessionId = 42; legacy.action = "emergency_reclaim";
        std::string legacyJson = SoftKvm::SerializeKvmControlSync(legacy);
        EXPECT_TRUE(legacyJson.find("controllerHostId") == std::string::npos);
        EXPECT_TRUE(legacyJson.find("roleUpdatedAtMs") == std::string::npos);

        // 旧版对端 JSON（无可选字段）解析安全取默认值
        auto old = SoftKvm::ParseKvmControlSync("{\"sessionId\":7,\"action\":\"switch_focus_handoff\",\"targetDisplayKey\":\"d1\"}");
        EXPECT_TRUE(old.has_value());
        EXPECT_TRUE(old->controllerHostId.empty());
        EXPECT_EQ(old->roleUpdatedAtMs, 0);

        SoftKvm::KvmControlSyncMessage sync{};
        sync.action = "role_sync"; sync.controllerHostId = "mac-host"; sync.roleUpdatedAtMs = 1765757002999LL;
        auto dec = SoftKvm::ParseKvmControlSync(SoftKvm::SerializeKvmControlSync(sync));
        EXPECT_TRUE(dec.has_value() && *dec == sync);

        // role_sync 即使字段为空 / 0 也必须显式写出（对端离线点被控 + 从未选过）
        SoftKvm::KvmControlSyncMessage empty{};
        empty.action = "role_sync";
        std::string emptyJson = SoftKvm::SerializeKvmControlSync(empty);
        EXPECT_TRUE(emptyJson.find("controllerHostId") != std::string::npos);
        EXPECT_TRUE(emptyJson.find("roleUpdatedAtMs") != std::string::npos);
        auto emptyDec = SoftKvm::ParseKvmControlSync(emptyJson);
        EXPECT_TRUE(emptyDec.has_value() && *emptyDec == empty);
    }

    // 15. 确定性 LWW 角色裁决：两端对同一输入必得一致结论
    void TestResolveKvmRoleSyncLww()
    {
        using SoftKvm::KvmRole;
        using SoftKvm::ResolveKvmRoleSync;

        // (1) 远端较新且指定远端为主控 -> 本机（Windows）被控，不回发
        auto r1 = ResolveKvmRoleSync("win", "windows", KvmRole::Controller, "win", 100, "mac", "macos", "mac", 200);
        EXPECT_EQ(r1.winner, "mac");
        EXPECT_EQ(r1.nextLocalRole, KvmRole::Controlled);
        EXPECT_EQ(r1.nextControllerHostId, "mac");
        EXPECT_EQ(r1.nextUpdatedAtMs, 200);
        EXPECT_TRUE(!r1.shouldEchoRoleSync);

        // (1b) 远端较新且 controllerHostId 为空（对端离线时手动点被控）-> 本机成为主控
        auto r1b = ResolveKvmRoleSync("win", "windows", KvmRole::Controlled, "mac", 100, "mac", "macos", "", 300);
        EXPECT_EQ(r1b.winner, "win");
        EXPECT_EQ(r1b.nextLocalRole, KvmRole::Controller);
        EXPECT_EQ(r1b.nextUpdatedAtMs, 300);
        EXPECT_TRUE(!r1b.shouldEchoRoleSync);

        // (2) 本机较新 -> 维持本地并回发；Controlled 且 controllerHostId 为空时补齐为 peerHostId
        auto r2 = ResolveKvmRoleSync("win", "windows", KvmRole::Controlled, "", 500, "mac", "macos", "win", 100);
        EXPECT_EQ(r2.winner, "mac");
        EXPECT_EQ(r2.nextLocalRole, KvmRole::Controlled);
        EXPECT_EQ(r2.nextControllerHostId, "mac");
        EXPECT_EQ(r2.nextUpdatedAtMs, 500);
        EXPECT_TRUE(r2.shouldEchoRoleSync);
        auto r2b = ResolveKvmRoleSync("win", "windows", KvmRole::Controller, "win", 500, "mac", "macos", "mac", 100);
        EXPECT_EQ(r2b.winner, "win");
        EXPECT_EQ(r2b.nextLocalRole, KvmRole::Controller);
        EXPECT_TRUE(r2b.shouldEchoRoleSync);

        // (3a) 时间戳相同且均 > 0、主控分歧 -> 字典序较小者为主控；两端视角一致
        auto w3 = ResolveKvmRoleSync("win", "windows", KvmRole::Controller, "win", 700, "mac", "macos", "mac", 700);
        auto m3 = ResolveKvmRoleSync("mac", "macos", KvmRole::Controller, "mac", 700, "win", "windows", "win", 700);
        EXPECT_EQ(w3.winner, "mac");
        EXPECT_EQ(m3.winner, "mac");
        EXPECT_EQ(w3.nextLocalRole, KvmRole::Controlled);
        EXPECT_EQ(m3.nextLocalRole, KvmRole::Controller);
        EXPECT_TRUE(!w3.shouldEchoRoleSync && !m3.shouldEchoRoleSync);

        // (3b) 均从未手动选过：macOS 为主控、Windows 为被控，updatedAtMs 保持 0
        auto w0 = ResolveKvmRoleSync("win", "windows", KvmRole::Controlled, "", 0, "mac", "macos", "", 0);
        auto m0 = ResolveKvmRoleSync("mac", "macos", KvmRole::Controlled, "", 0, "win", "windows", "", 0);
        EXPECT_EQ(w0.winner, "mac");
        EXPECT_EQ(m0.winner, "mac");
        EXPECT_EQ(w0.nextLocalRole, KvmRole::Controlled);
        EXPECT_EQ(m0.nextLocalRole, KvmRole::Controller);
        EXPECT_EQ(w0.nextUpdatedAtMs, 0);
        EXPECT_EQ(m0.nextUpdatedAtMs, 0);

        // (3c) 同 OS 取字典序较小 hostId
        auto s1 = ResolveKvmRoleSync("win-b", "windows", KvmRole::Controlled, "", 0, "win-a", "windows", "", 0);
        auto s2 = ResolveKvmRoleSync("win-a", "windows", KvmRole::Controlled, "", 0, "win-b", "windows", "", 0);
        EXPECT_EQ(s1.winner, "win-a");
        EXPECT_EQ(s2.winner, "win-a");
        EXPECT_EQ(s1.nextLocalRole, KvmRole::Controlled);
        EXPECT_EQ(s2.nextLocalRole, KvmRole::Controller);
    }

    // 16. 状态机角色硬门控：被控端不跨出但保留返回边缝；主控端拒收 CrossEnter / 注入批次
    void TestRoleGatingStateMachine()
    {
        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-disp-1";
        winDisp.isActive = true;
        winDisp.boundsX = 0; winDisp.boundsY = 0; winDisp.boundsW = 1920; winDisp.boundsH = 1080;
        winDisp.orientedWidthMm = 531.0; winDisp.orientedHeightMm = 299.0;
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-disp-1";
        macDisp.isActive = true;
        macDisp.boundsX = 0; macDisp.boundsY = 0; macDisp.boundsW = 1920; macDisp.boundsH = 1080;
        macDisp.orientedWidthMm = 531.0; macDisp.orientedHeightMm = 299.0;
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host"; winTopo.activeDisplayCount = 1; winTopo.displays = { winDisp };
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host"; macTopo.activeDisplayCount = 1; macTopo.displays = { macDisp };
        PeerProtocol::SharedPeerLayout layout = PeerLayout::MakeDefaultLayout("mac-host", macDisp, "win-host", winDisp, 1000);

        // (a) Symmetric v2 去角色化：即使旧配置 role == Controlled，仍可对等 Toggle ON、跨出、切源跟随！
        SoftKvm::SoftKvmStateMachine winSm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.followFocusOnInputSwitch = true;
        cfg.role = SoftKvm::KvmRole::Controlled;
        winSm.Configure(cfg, "win-host");
        winSm.UpdateContext(true, winTopo, macTopo, layout);
        auto trig = winSm.ToggleCrossingMode(10);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_EQ(trig.toggleRejectReason, SoftKvm::ToggleRejectReason::None);
        EXPECT_TRUE(trig.updatePortalVisual.has_value());
        auto edge = winSm.OnLocalCursorAt(0.0, 540.0, -5, 0, 20);
        EXPECT_TRUE(edge.sendCrossEnter.has_value());
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        winSm.OnAbortOrDisconnect("reset");
        auto handoff = winSm.OnLocalSwitchedDisplayToPeer(30);
        EXPECT_TRUE(handoff.sendCrossEnter.has_value());
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        winSm.OnAbortOrDisconnect("reset");
        SoftKvm::KvmControlSyncMessage handoffMsg{};
        handoffMsg.action = "switch_focus_handoff";
        auto handoffSync = winSm.OnRemoteControlSync(handoffMsg, 40);
        EXPECT_TRUE(handoffSync.sendCrossEnter.has_value());
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);

        // (b) 收到对端 0x30 CrossEnter -> 进入 PooledLocalFocus 并支持反向推边发 0x30 跨回对端
        winSm.OnAbortOrDisconnect("reset");
        SoftKvm::KvmCrossEnterMessage enterMsg{};
        enterMsg.sessionId = 9;
        enterMsg.fromHostId = "mac-host";
        enterMsg.targetDisplayKey = "win-disp-1";
        enterMsg.entryX = 1500.0;
        enterMsg.entryY = 540.0;
        enterMsg.swapCmdCtrl = true;
        enterMsg.tsMs = 100;
        auto entered = winSm.OnRemoteCrossEnter(enterMsg, 100);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(entered.warpLocalCursor.has_value());
        SoftKvm::KvmInputBatch armB{};
        armB.sessionId = 9;
        armB.batchFlags = SoftKvm::kBatchFlagCrossingArmedOnRemote;
        winSm.OnRemoteInputBatch(armB, 110);
        EXPECT_TRUE(winSm.CrossingArmedOnRemote());
        winSm.OnLocalCursorAt(40.0, 540.0, -10, 0, 120);
        auto back = winSm.OnLocalCursorAt(0.0, 540.0, -40, 0, 130);
        EXPECT_TRUE(back.sendCrossEnter.has_value());
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);

        // (c) 无论 role 字段为 Controller 或 Controlled：均对等接受 CrossEnter 与 0x32，且静默忽略旧版 role_sync！
        SoftKvm::SoftKvmStateMachine macSm;
        SoftKvm::SoftKvmConfig mcfg{};
        mcfg.enabled = true;
        mcfg.role = SoftKvm::KvmRole::Controller;
        mcfg.controllerHostId = "mac-host";
        mcfg.roleUpdatedAtMs = 4242;
        macSm.Configure(mcfg, "mac-host");
        macSm.UpdateContext(true, macTopo, winTopo, layout);
        SoftKvm::KvmControlSyncMessage legacyRoleSync{};
        legacyRoleSync.action = "role_sync";
        legacyRoleSync.controllerHostId = "win-host";
        legacyRoleSync.roleUpdatedAtMs = 9999;
        auto ignoredRoleSync = macSm.OnRemoteControlSync(legacyRoleSync, 150);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(!ignoredRoleSync.sendControlSync.has_value());

        SoftKvm::KvmCrossEnterMessage fromWin{};
        fromWin.sessionId = 77;
        fromWin.fromHostId = "win-host";
        fromWin.targetDisplayKey = "mac-disp-1";
        fromWin.entryX = 10.0;
        fromWin.entryY = 10.0;
        fromWin.swapCmdCtrl = true;
        fromWin.tsMs = 200;
        auto accepted = macSm.OnRemoteCrossEnter(fromWin, 200);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(accepted.warpLocalCursor.has_value());
        EXPECT_TRUE(!accepted.sendRoleSync.has_value());
        SoftKvm::KvmInputBatch inputB{};
        inputB.sessionId = 77;
        auto acceptedBatch = macSm.OnRemoteInputBatch(inputB, 600);
        EXPECT_TRUE(!acceptedBatch.sendControlSync.has_value());
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledLocalFocus);
    }

    // 17. RemoteInjectQueue 合并连续 MouseMoveRelative 时保留最早非零 enqueueUs、保持栅栏顺序并统计压缩比
    void TestRemoteInjectQueueEnqueueUsAndMoveMetrics()
    {
        SoftKvm::RemoteInjectQueue q;

        // 1) 首条未打标(0) + 次条打标(5000) + 第三条较晚(5800) -> 采纳最早非零 5000，跨 Warp/Button/Key 栅栏断开
        q.Enqueue({ SoftKvm::PendingInjectKind::WarpAbsolute, false, false, 0, 12, 100, 200, 4900 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseMoveRelative, false, false, 0, 12, 10, -5, 0 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseMoveRelative, false, false, 0, 12, 20, 15, 5000 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseMoveRelative, false, true,  0, 12, -4, 2, 5800 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseButton, true, false, 1, 12, 0, 0, 5900 });
        // 按钮栅栏后新的移动组：先 7200 再 6800 -> 保留更早的 6800
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseMoveRelative, false, false, 0, 12, 3, 4, 7200 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseMoveRelative, false, false, 0, 12, 7, 6, 6800 });
        q.Enqueue({ SoftKvm::PendingInjectKind::KeyHid, true, false, 0x0004, 12, 0, 0, 7500 });

        EXPECT_EQ(q.Size(), 5u);
        EXPECT_EQ(q.EnqueuedMoveOps(), 5u);

        uint64_t enqueuedMovesInDrain = 0;
        auto ops = q.DrainAll(&enqueuedMovesInDrain);
        EXPECT_EQ(enqueuedMovesInDrain, 5u);
        EXPECT_EQ(q.EnqueuedMoveOps(), 5u);
        EXPECT_EQ(q.DrainedMoveOps(), 2u);
        EXPECT_EQ(ops.size(), 5u);

        EXPECT_EQ(ops[0].kind, SoftKvm::PendingInjectKind::WarpAbsolute);
        EXPECT_EQ(ops[0].enqueueUs, 4900u);

        EXPECT_EQ(ops[1].kind, SoftKvm::PendingInjectKind::MouseMoveRelative);
        EXPECT_EQ(ops[1].x, 26);
        EXPECT_EQ(ops[1].y, 12);
        EXPECT_TRUE(ops[1].checkReturnSeam);
        EXPECT_EQ(ops[1].enqueueUs, 5000u);

        EXPECT_EQ(ops[2].kind, SoftKvm::PendingInjectKind::MouseButton);
        EXPECT_EQ(ops[2].enqueueUs, 5900u);

        EXPECT_EQ(ops[3].kind, SoftKvm::PendingInjectKind::MouseMoveRelative);
        EXPECT_EQ(ops[3].x, 10);
        EXPECT_EQ(ops[3].y, 10);
        EXPECT_EQ(ops[3].enqueueUs, 6800u);

        EXPECT_EQ(ops[4].kind, SoftKvm::PendingInjectKind::KeyHid);
        EXPECT_EQ(ops[4].enqueueUs, 7500u);
    }

    void TestCrossMouseProtocolAndScaling()
    {
        using namespace SoftKvm;
        KvmInputBatch packet{};
        packet.sessionId = 17;
        packet.events = { KvmInputRecord::MakeMouseMove(1, -1), KvmInputRecord::MakeMouseButton(MouseButtonCode::Right, true) };
        packet.batchFlags = 0x10; // Legacy MotionLease claim; never opt in implicitly.
        EXPECT_TRUE(packet.IsMotionLeaseClaim() && !packet.HasRawUnscaledMouseDelta());
        packet.batchFlags |= kBatchFlagRawUnscaledMouseDelta;
        auto const bytes = EncodeKvmInputBatch(packet);
        EXPECT_TRUE(bytes && bytes->size() == 32 && bytes->at(7) == 0x50);
        auto const parsed = DecodeKvmInputBatch(bytes->data(), bytes->size());
        EXPECT_TRUE(parsed && parsed->HasRawUnscaledMouseDelta() && parsed->IsMotionLeaseClaim());

        CrossMouseScaler scaler;
        auto const step = [&](int32_t x, int32_t y, double scale, uint64_t us, uint32_t sid = 7) {
            PendingInjectOp move{};
            move.sessionId = sid;
            move.enqueueUs = us;
            move.x = x;
            move.y = y;
            move.rawUnscaledMouseDelta = true;
            move.PrepareMove(scaler, scale);
            return move;
        };
        int x = 0, y = 0;
        for (int j = 1; j <= 16; ++j)
        {
            auto const op = step(1, -1, 0.6875, j * 1000);
            x += op.x;
            y += op.y;
        }
        EXPECT_EQ(x, 11);
        EXPECT_EQ(y, -11);
        EXPECT_EQ(step(1, 0, 0.25, 17000).x, 0);
        EXPECT_EQ(step(1, 0, 0.25, 18000).x, 1);
        EXPECT_EQ(step(0, -2, 0.25, 19000).x, 0);
        EXPECT_EQ(step(1, 0, 0.25, 20000, 8).x, 0);
        EXPECT_EQ(step(1, 0, 0.25, 20000 + CrossMouseScaler::idleUs, 8).x, 0);
        EXPECT_EQ(step(1, 0, 0.3, 300000, 8).x, 0);
        EXPECT_EQ(step(INT32_MIN, INT32_MAX, 2.0, 301000).x, INT32_MIN);
        EXPECT_EQ(step(1, 0, 2.0, 302000).x, 2);
        EXPECT_EQ(step(3, 0, NAN, 303000).x, 3);
        EXPECT_EQ(step(16, -16, 0.0, 304000).x, 4);
        EXPECT_EQ(step(16, -16, 5.0, 305000).y, -32);
        std::mt19937 rng(1042);
        for (int factor = 25; factor <= 200; ++factor)
        {
            scaler.Reset();
            int sum = 0, result = 0;
            for (int j = 0; j < 2000; ++j)
            {
                int const dx = static_cast<int>(rng() % 51) - 25;
                sum += dx;
                result += step(dx, 0, factor / 100.0, j * 1000).x;
                EXPECT_NEAR(result, sum * factor / 100.0, 0.500001);
            }
        }

        RemoteInjectQueue q;
        PendingInjectOp op{};
        op.x = 2;
        op.sessionId = 1;
        q.Enqueue(op);
        op.rawUnscaledMouseDelta = true;
        q.Enqueue(op);
        q.Enqueue(op);
        op.rawUnscaledMouseDelta = false;
        q.Enqueue(op);
        auto group = q.DrainAll();
        EXPECT_EQ(group.size(), 3u);
        for (auto& item : group) item.PrepareMove(scaler, 2);
        EXPECT_EQ(group[0].x, 2);
        EXPECT_EQ(group[1].x, 8);
        EXPECT_EQ(group[2].x, 2);
        op.rawUnscaledMouseDelta = true;
        for (auto kind : { PendingInjectKind::MouseWheel, PendingInjectKind::MouseButton,
                           PendingInjectKind::KeyHid, PendingInjectKind::WarpAbsolute })
        {
            op.kind = kind;
            op.PrepareMove(scaler, 2);
            EXPECT_EQ(op.x, 2);
        }
    }

    // 18. LatencyHistogram 与 KvmSessionTelemetryWindow 百分位、阈值计数、合并压缩比与摘要格式验证
    void TestLatencyHistogramAndTelemetryWindow()
    {
        SoftKvm::LatencyHistogram hist;
        EXPECT_EQ(hist.Count(), 0u);
        EXPECT_NEAR(hist.P50(), 0.0, 1e-9);
        EXPECT_NEAR(hist.P95(), 0.0, 1e-9);
        EXPECT_NEAR(hist.Max(), 0.0, 1e-9);

        // 1..100 均匀样本：p50 == 50, p95 == 95, max == 100, >10 == 90, >20 == 80
        for (int i = 1; i <= 100; ++i)
        {
            hist.Record(static_cast<double>(i));
        }
        EXPECT_EQ(hist.Count(), 100u);
        EXPECT_EQ(hist.SampleCount(), 100u);
        EXPECT_NEAR(hist.P50(), 50.0, 1e-9);
        EXPECT_NEAR(hist.P95(), 95.0, 1e-9);
        EXPECT_NEAR(hist.Max(), 100.0, 1e-9);
        EXPECT_EQ(hist.CountOver(10.0), 90u);
        EXPECT_EQ(hist.CountOver(20.0), 80u);

        // 环形缓冲溢出测试（>512 样本）：窗口内早期峰值 999.0 虽已被覆盖，Max() 仍精确保留 999.0
        hist.Reset();
        hist.Record(999.0);
        for (int i = 0; i < 600; ++i)
        {
            hist.Record(4.0);
        }
        EXPECT_EQ(hist.Count(), 601u);
        EXPECT_EQ(hist.SampleCount(), SoftKvm::LatencyHistogram::kCapacity);
        EXPECT_NEAR(hist.P50(), 4.0, 1e-9);
        EXPECT_NEAR(hist.P95(), 4.0, 1e-9);
        EXPECT_NEAR(hist.Max(), 999.0, 1e-9);

        // KvmSessionTelemetryWindow 综合校验
        SoftKvm::KvmSessionTelemetryWindow win;
        EXPECT_TRUE(!win.HasActivity());
        win.RecordBatchArrival(false, 0.0);
        win.RecordBatchArrival(true, 4.0);
        win.RecordBatchArrival(true, 4.0);
        win.RecordBatchArrival(true, 12.5); // >10ms
        win.RecordBatchArrival(true, 25.0); // >10ms && >20ms
        EXPECT_EQ(win.batchCount, 5u);
        EXPECT_EQ(win.batchGapOver10Ms, 2u);
        EXPECT_EQ(win.batchGapOver20Ms, 1u);
        EXPECT_NEAR(win.EffectiveBatchHz(2.0), 2.5, 1e-6);

        win.RecordStateLockWaitUs(15.0);
        win.RecordStateLockWaitUs(80.0);
        win.RecordQueueDelayUs(40.0);
        win.RecordQueueDelayUs(120.0);
        win.RecordSendInputUs(25.0, true);
        win.RecordSendInputUs(60.0, false);
        win.RecordMoves(100, 25);
        win.armedSlowPathHits = 3;
        win.haloPosts = 2;
        win.keyOps = 7;
        win.buttonOps = 4;
        win.wheelOps = 2;
        win.keySweepCount = 1;

        EXPECT_TRUE(win.HasActivity());
        EXPECT_EQ(win.sendInputFailCount, 1u);
        EXPECT_NEAR(win.MoveCoalesceRatio(), 4.0, 1e-6);

        std::string summary = win.FormatSummary(42, 2.0);
        EXPECT_TRUE(summary.find("[KVM-TEL]") != std::string::npos);
        EXPECT_TRUE(summary.find("sid=#42") != std::string::npos);
        EXPECT_TRUE(summary.find("win=2.00s") != std::string::npos);
        EXPECT_TRUE(summary.find("hz=2.5") != std::string::npos);
        EXPECT_TRUE(summary.find(">10=2 >20=1") != std::string::npos);
        EXPECT_TRUE(summary.find("fail=1") != std::string::npos);
        EXPECT_TRUE(summary.find("moves=100->25(4.00x)") != std::string::npos);
        EXPECT_TRUE(summary.find("ops(key=7 btn=4 whl=2 sweep=1)") != std::string::npos);
        EXPECT_TRUE(summary.find("armed=3 halo=2") != std::string::npos);

        win.ResetWindow();
        EXPECT_TRUE(!win.HasActivity());
        EXPECT_EQ(win.batchCount, 0u);
        EXPECT_EQ(win.moveBatchCount, 0u);
        EXPECT_EQ(win.enqueuedMoves, 0u);
        EXPECT_EQ(win.drainedMoves, 0u);
    }

    // 19. 纯鼠标移动包间隔过滤（不受 100ms keepalive / 纯按键包污染）与长停顿/停手边界校验
    void TestPureMoveGapAndStallTelemetry()
    {
        // (a) 交替模拟 100ms keepalive、纯按键包与 4ms 连续移动包
        SoftKvm::KvmSessionTelemetryWindow win;
        win.RecordBatchArrival(false, 0.0);
        win.RecordBatchArrival(true, 100.0); // keepalive
        win.RecordBatchArrival(true, 100.0); // keepalive
        win.RecordBatchArrival(true, 35.0);  // pure key packet
        // 纯非移动阶段应输出 moveGapMs(p50/p95/max)=n/a
        {
            std::string noMoveSummary = win.FormatSummary(7, 2.0);
            EXPECT_TRUE(noMoveSummary.find("moveGapMs(p50/p95/max)=n/a") != std::string::npos);
            EXPECT_TRUE(noMoveSummary.find("moveStall(>40/80/150)=0/0/0") != std::string::npos);
        }

        // 模拟 10 个连续 4ms 纯移动包（中间穿插 keepalive 与纯键盘包到 RecordBatchArrival）
        win.RecordBatchArrival(true, 4.0);
        win.RecordMoveBatchArrival(false, 0.0);
        for (int i = 0; i < 9; ++i)
        {
            win.RecordBatchArrival(true, 100.0); // keepalive 仅计入全量 batchGapMs
            win.RecordBatchArrival(true, 45.0);  // 纯键盘包仅计入全量 batchGapMs
            win.RecordBatchArrival(true, 4.0);
            win.RecordMoveBatchArrival(true, 4.0);
        }
        EXPECT_EQ(win.moveBatchCount, 10u);
        EXPECT_EQ(win.moveBatchGapMs.Count(), 9u);
        EXPECT_NEAR(win.moveBatchGapMs.P50(), 4.0, 1e-9);
        EXPECT_NEAR(win.moveBatchGapMs.P95(), 4.0, 1e-9);
        EXPECT_NEAR(win.moveBatchGapMs.Max(), 4.0, 1e-9);
        EXPECT_NEAR(win.moveMaxActiveGapMs, 4.0, 1e-9);
        EXPECT_EQ(win.moveStallOver40Ms, 0u);
        EXPECT_EQ(win.moveStallOver80Ms, 0u);
        EXPECT_EQ(win.moveStallOver150Ms, 0u);
        EXPECT_NEAR(win.EffectiveMoveBatchHz(2.0), 5.0, 1e-6);
        // 确认全量 batchGapMs 确实包含 keepalive 的 100ms，证明二者独立隔离
        EXPECT_NEAR(win.batchGapMs.Max(), 100.0, 1e-9);

        // (b) 长停顿与停手边界测试：4.0 / 55.0 / 95.0 / 420.0 (250..1500ms) / 2200.0 (停手 >1500ms)
        SoftKvm::KvmSessionTelemetryWindow stallWin;
        stallWin.RecordMoveBatchArrival(false, 0.0);
        stallWin.RecordMoveBatchArrival(true, 4.0);
        stallWin.RecordMoveBatchArrival(true, 55.0);   // >40
        stallWin.RecordMoveBatchArrival(true, 95.0);   // >40, >80
        stallWin.RecordMoveBatchArrival(true, 420.0);  // >40, >80, >150, 且 >250ms 不入直方图
        stallWin.RecordMoveBatchArrival(true, 2200.0); // >1500ms 停手，不入直方图也不计停顿/max

        EXPECT_EQ(stallWin.moveBatchCount, 6u);
        EXPECT_EQ(stallWin.moveStallOver40Ms, 3u);
        EXPECT_EQ(stallWin.moveStallOver80Ms, 2u);
        EXPECT_EQ(stallWin.moveStallOver150Ms, 1u);
        EXPECT_NEAR(stallWin.moveMaxActiveGapMs, 420.0, 1e-9);
        // 直方图仅含 4.0, 55.0, 95.0（不含 420.0 与 2200.0）
        EXPECT_EQ(stallWin.moveBatchGapMs.Count(), 3u);
        EXPECT_NEAR(stallWin.moveBatchGapMs.P50(), 55.0, 1e-9);
        EXPECT_NEAR(stallWin.moveBatchGapMs.P95(), 95.0, 1e-9);
        EXPECT_NEAR(stallWin.moveBatchGapMs.Max(), 95.0, 1e-9);
        EXPECT_TRUE(stallWin.HasActivity());

        std::string summary = stallWin.FormatSummary(99, 2.0);
        EXPECT_TRUE(summary.find("moveGapMs(p50/p95/max)=55.0/95.0/420.0") != std::string::npos);
        EXPECT_TRUE(summary.find("moveStall(>40/80/150)=3/2/1") != std::string::npos);
        EXPECT_TRUE(summary.find("moveHz=3") != std::string::npos);

        // (c) 仅有 250ms..1500ms 停顿样本（直方图为空但 moveMaxActiveGapMs > 0）时安全格式化
        SoftKvm::KvmSessionTelemetryWindow onlyStallWin;
        onlyStallWin.RecordMoveBatchArrival(false, 0.0);
        onlyStallWin.RecordMoveBatchArrival(true, 420.0);
        EXPECT_EQ(onlyStallWin.moveBatchGapMs.Count(), 0u);
        EXPECT_NEAR(onlyStallWin.moveMaxActiveGapMs, 420.0, 1e-9);
        std::string onlyStallSummary = onlyStallWin.FormatSummary(100, 1.0);
        EXPECT_TRUE(onlyStallSummary.find("moveGapMs(p50/p95/max)=n/a/n/a/420.0") != std::string::npos);
        EXPECT_TRUE(onlyStallSummary.find("moveStall(>40/80/150)=1/1/1") != std::string::npos);

        // (d) ResetWindow 完整清零全部新增字段
        stallWin.ResetWindow();
        EXPECT_TRUE(!stallWin.HasActivity());
        EXPECT_EQ(stallWin.moveBatchCount, 0u);
        EXPECT_EQ(stallWin.moveBatchGapMs.Count(), 0u);
        EXPECT_NEAR(stallWin.moveMaxActiveGapMs, 0.0, 1e-9);
        EXPECT_EQ(stallWin.moveStallOver40Ms, 0u);
        EXPECT_EQ(stallWin.moveStallOver80Ms, 0u);
        EXPECT_EQ(stallWin.moveStallOver150Ms, 0u);
    }

    // 辅助：构造双机标准并排拓扑（Win 1920x1080 左 | Mac 2560x1440 右）
    struct DualHostTestFixture
    {
        PeerProtocol::PeerDisplayDescriptor winDisp{};
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        PeerProtocol::PeerHostTopology winTopo{};
        PeerProtocol::PeerHostTopology macTopo{};
        PeerProtocol::SharedPeerLayout layout{};
        SoftKvm::SoftKvmStateMachine winSm; // Controller
        SoftKvm::SoftKvmStateMachine macSm; // Controlled

        DualHostTestFixture()
        {
            winDisp.displayKey = "win-1";
            winDisp.isActive = true;
            winDisp.isPrimary = true;
            winDisp.boundsX = 0.0; winDisp.boundsY = 0.0;
            winDisp.boundsW = 1920.0; winDisp.boundsH = 1080.0;
            winDisp.orientedWidthMm = 597.0; winDisp.orientedHeightMm = 336.0;

            macDisp.displayKey = "mac-1";
            macDisp.isActive = true;
            macDisp.isPrimary = true;
            macDisp.boundsX = 0.0; macDisp.boundsY = 0.0;
            macDisp.boundsW = 2560.0; macDisp.boundsH = 1440.0;
            macDisp.orientedWidthMm = 597.0; macDisp.orientedHeightMm = 336.0;

            winTopo.hostId = "win-host";
            winTopo.os = "windows";
            winTopo.activeDisplayCount = 1;
            winTopo.displays = { winDisp };

            macTopo.hostId = "mac-host";
            macTopo.os = "macos";
            macTopo.activeDisplayCount = 1;
            macTopo.displays = { macDisp };

            layout = PeerLayout::MakeDefaultLayout("win-host", winDisp, "mac-host", macDisp, 1000);

            SoftKvm::SoftKvmConfig wCfg{};
            wCfg.enabled = true;
            wCfg.role = SoftKvm::KvmRole::Controller;
            winSm.Configure(wCfg, "win-host");
            winSm.UpdateContext(true, winTopo, macTopo, layout);

            SoftKvm::SoftKvmConfig mCfg{};
            mCfg.enabled = true;
            mCfg.role = SoftKvm::KvmRole::Controlled;
            macSm.Configure(mCfg, "mac-host");
            macSm.UpdateContext(true, macTopo, winTopo, layout);
        }
    };

    // 20. V1: 高速急停 0 反弹（< 28ms 硬驻留期间无论如何猛推进入边均 0 反弹，双端同构）
    void TestV1HighSpeedStopZeroRebound()
    {
        DualHostTestFixture f;
        f.winSm.ToggleCrossingMode(1000);
        auto enterFx = f.winSm.OnLocalCursorAt(1919.0, 540.0, 40, 0, 1000, 1000);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(enterFx.sendCrossEnter.has_value());
        EXPECT_NEAR(enterFx.sendCrossEnter->entryX, 6.0, 0.1);

        // 对端接收 0x30 进入 PooledLocalFocus 并立即收到带 crossingArmedOnRemote 的首帧 keepalive
        auto recvFx = f.macSm.OnRemoteCrossEnter(*enterFx.sendCrossEnter, 1000);
        EXPECT_EQ(f.macSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_NEAR(recvFx.warpLocalCursor->first, 6.0, 0.1);
        {
            SoftKvm::KvmInputBatch b{};
            b.sessionId = enterFx.sendCrossEnter->sessionId;
            b.batchFlags = SoftKvm::kBatchFlagKeepalive | SoftKvm::kBatchFlagCrossingArmedOnRemote;
            f.macSm.OnRemoteInputBatch(b, 1002);
        }
        EXPECT_TRUE(f.macSm.CrossingArmedOnRemote());

        // < 28ms 内连续猛烈反向推左墙（模拟高速急停回弹），必须 0 反弹
        for (uint64_t t = 1004; t <= 1027; t += 4)
        {
            auto fx = f.macSm.OnLocalCursorAt(0.0, 720.0, -35, 0, static_cast<int64_t>(t), t);
            EXPECT_EQ(f.macSm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_TRUE(!fx.sendCrossEnter.has_value());
            EXPECT_TRUE(!fx.sendCrossLeave.has_value());
        }

        // 同样验证返回直入 PooledLocalFocus 后 < 28ms 内猛推右墙 0 反弹
        SoftKvm::KvmCrossLeaveMessage leave{};
        leave.sessionId = enterFx.sendCrossEnter->sessionId;
        leave.returnDisplayKey = "win-1";
        leave.returnX = 1913.0;
        leave.returnY = 540.0;
        leave.reason = "edge_return";
        f.winSm.OnRemoteCrossLeave(leave, 2000);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        for (uint64_t t = 2005; t <= 2027; t += 5)
        {
            auto fx = f.winSm.OnLocalCursorAt(1919.0, 540.0, 35, 0, static_cast<int64_t>(t), t);
            EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_TRUE(!fx.sendCrossEnter.has_value());
        }
    }

    // 21. V2: 1s 内 5 次连续对称往返（0 误丢、0 反弹）
    void TestV2FiveRoundTripsInOneSecondContinuousHold()
    {
        DualHostTestFixture f;
        uint64_t t = 1000;
        f.winSm.ToggleCrossingMode(static_cast<int64_t>(t));
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::PooledLocalFocus);

        for (int round = 0; round < 5; ++round)
        {
            // Win -> Mac（单程 100ms，5 往返总计 1000ms）
            t += 10;
            auto enterFx = f.winSm.OnLocalCursorAt(1919.0, 540.0, 12, 0, static_cast<int64_t>(t), t);
            EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_TRUE(enterFx.sendCrossEnter.has_value());
            EXPECT_TRUE(f.winSm.CrossingArmedOnRemote());

            auto recvEnter = f.macSm.OnRemoteCrossEnter(*enterFx.sendCrossEnter, t);
            EXPECT_EQ(f.macSm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_NEAR(recvEnter.warpLocalCursor->first, 6.0, 0.1);
            {
                SoftKvm::KvmInputBatch b{};
                b.sessionId = enterFx.sendCrossEnter->sessionId;
                b.batchFlags = SoftKvm::kBatchFlagKeepalive | SoftKvm::kBatchFlagCrossingArmedOnRemote;
                f.macSm.OnRemoteInputBatch(b, t + 2);
            }

            // 向内移动 >= 14px 解锁路径 A，且满足 >= 28ms 驻留后对称 0x30 跨回 Win
            t += 30;
            f.macSm.OnLocalCursorAt(25.0, 720.0, 19, 0, static_cast<int64_t>(t), t);
            t += 30;
            auto backFx = f.macSm.OnLocalCursorAt(0.0, 720.0, -25, 0, static_cast<int64_t>(t), t);
            EXPECT_EQ(f.macSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_TRUE(backFx.sendCrossEnter.has_value());
            EXPECT_NEAR(backFx.sendCrossEnter->entryX, 1913.0, 0.5);

            // Win 收到对端 0x30 显形光标回到 PooledLocalFocus
            auto retFx = f.winSm.OnRemoteCrossEnter(*backFx.sendCrossEnter, t);
            EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_TRUE(retFx.warpLocalCursor.has_value());
            EXPECT_NEAR(retFx.warpLocalCursor->first, 1913.0, 0.5);

            // 在 Win 向内离开 >= 14px 并满 >= 28ms，准备下一轮往返
            t += 30;
            f.winSm.OnLocalCursorAt(1890.0, 540.0, -23, 0, static_cast<int64_t>(t), t);
            t += 30;
            f.winSm.OnLocalCursorAt(1915.0, 540.0, 25, 0, static_cast<int64_t>(t), t);
            EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        }
        EXPECT_TRUE((t - 1000) <= 1000);
    }

    // 22. V3: 浅跨 8px（未达 14px 路径 A）在 >= 28ms 后外推累计 10px 穿回，且向内移动清零累计
    void TestV3ShallowCrossingOutwardPush10PxReturn()
    {
        DualHostTestFixture f;
        f.winSm.ToggleCrossingMode(1000);
        auto enterFx = f.winSm.OnLocalCursorAt(1919.0, 540.0, 8, 0, 1000, 1000);
        EXPECT_TRUE(enterFx.sendCrossEnter.has_value());

        f.macSm.OnRemoteCrossEnter(*enterFx.sendCrossEnter, 1000);
        {
            SoftKvm::KvmInputBatch b{};
            b.sessionId = enterFx.sendCrossEnter->sessionId;
            b.batchFlags = SoftKvm::kBatchFlagKeepalive | SoftKvm::kBatchFlagCrossingArmedOnRemote;
            f.macSm.OnRemoteInputBatch(b, 1002);
        }

        // 仅浅移至 x = 8.0（dPerp = 8.0 < 14.0，路径 A 未解锁）
        f.macSm.OnLocalCursorAt(8.0, 720.0, 2, 0, 1010, 1010);
        EXPECT_TRUE(!f.macSm.BounceGuard().spatialCleared);

        // 已满 >= 28ms（t = 1040），先外推 6px（8 -> 2），累计 6 < 10 -> 拦截
        auto push1 = f.macSm.OnLocalCursorAt(2.0, 720.0, -6, 0, 1040, 1040);
        EXPECT_EQ(f.macSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(!push1.sendCrossEnter.has_value());

        // 轻微向内移动 2px（2 -> 4）-> outwardAccum 必须立即归零！
        f.macSm.OnLocalCursorAt(4.0, 720.0, 2, 0, 1050, 1050);
        EXPECT_NEAR(f.macSm.BounceGuard().outwardAccum, 0.0, 1e-6);

        // 再次外推 4px（4 -> 0，累计 4）+ 撞墙外推 4px（累计 8 < 10）-> 仍拦截
        auto push2 = f.macSm.OnLocalCursorAt(0.0, 720.0, -4, 0, 1060, 1060);
        EXPECT_TRUE(!push2.sendCrossEnter.has_value());
        auto push3 = f.macSm.OnLocalCursorAt(0.0, 720.0, -4, 0, 1070, 1070);
        EXPECT_TRUE(!push3.sendCrossEnter.has_value());

        // 再撞墙外推 2px -> 累计达到 10.0px -> 路径 B 解锁，精确穿回！
        auto push4 = f.macSm.OnLocalCursorAt(0.0, 720.0, -2, 0, 1080, 1080);
        EXPECT_EQ(f.macSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_TRUE(push4.sendCrossEnter.has_value());
        EXPECT_NEAR(push4.sendCrossEnter->entryX, 1913.0, 0.5);
    }

    // 23. V4: 10,000 帧 ±3px 高频抖动 0 误跨（双端 PooledLocalFocus 均零误跨）
    void TestV4TenThousandFrameJitterZeroFalseCross()
    {
        DualHostTestFixture f;
        f.winSm.ToggleCrossingMode(1000);
        auto enterFx = f.winSm.OnLocalCursorAt(1919.0, 540.0, 10, 0, 1000, 1000);
        f.macSm.OnRemoteCrossEnter(*enterFx.sendCrossEnter, 1000);
        {
            SoftKvm::KvmInputBatch b{};
            b.sessionId = enterFx.sendCrossEnter->sessionId;
            b.batchFlags = SoftKvm::kBatchFlagKeepalive | SoftKvm::kBatchFlagCrossingArmedOnRemote;
            f.macSm.OnRemoteInputBatch(b, 1002);
        }

        // 落点 x = 6.0，满 28ms 后注入 10,000 帧 ±3px 震荡抖动（6 -> 3 -> 6 -> 9 -> 6）
        static constexpr double kPattern[4] = { 3.0, 6.0, 9.0, 6.0 };
        static constexpr int32_t kDx[4] = { -3, 3, 3, -3 };
        uint64_t t = 1040;
        for (int i = 0; i < 10000; ++i)
        {
            int idx = i & 3;
            auto fx = f.macSm.OnLocalCursorAt(kPattern[idx], 720.0, kDx[idx], 0, static_cast<int64_t>(t), t);
            EXPECT_EQ(f.macSm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_TRUE(!fx.sendCrossEnter.has_value());
            t += 2;
        }

        // 返回 PooledLocalFocus 落点 1913.0，同样注入 10,000 帧 ±3px 震荡抖动（1916 -> 1913 -> 1910 -> 1913）
        SoftKvm::KvmCrossLeaveMessage leave{};
        leave.sessionId = enterFx.sendCrossEnter->sessionId;
        leave.returnDisplayKey = "win-1";
        leave.returnX = 1913.0;
        leave.returnY = 540.0;
        leave.reason = "edge_return";
        f.winSm.OnRemoteCrossLeave(leave, 30000);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        static constexpr double kWinPattern[4] = { 1916.0, 1913.0, 1910.0, 1913.0 };
        static constexpr int32_t kWinDx[4] = { 3, -3, -3, 3 };
        t = 30040;
        for (int i = 0; i < 10000; ++i)
        {
            int idx = i & 3;
            auto fx = f.winSm.OnLocalCursorAt(kWinPattern[idx], 540.0, kWinDx[idx], 0, static_cast<int64_t>(t), t);
            EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_TRUE(!fx.sendCrossEnter.has_value());
            t += 2;
        }
    }

    // 24. V5: 旧版 2px 入站落点钳位至 6px + 三明治对侧边缝不受 EntryBounceGuard 阻塞
    void TestV5LegacyTwoPxInboundClampingAndOppositeSeamUnblocked()
    {
        // 三明治：[Win Left 0..1920] | [Mac Mid 0..2560] | [Win Right 1920..3840]
        PeerProtocol::PeerDisplayDescriptor w1{};
        w1.displayKey = "win-left"; w1.isActive = true; w1.isPrimary = true;
        w1.boundsX = 0.0; w1.boundsY = 0.0; w1.boundsW = 1920.0; w1.boundsH = 1080.0;
        w1.orientedWidthMm = 597.0; w1.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor w2{};
        w2.displayKey = "win-right"; w2.isActive = true;
        w2.boundsX = 1920.0; w2.boundsY = 0.0; w2.boundsW = 1920.0; w2.boundsH = 1080.0;
        w2.orientedWidthMm = 597.0; w2.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor macMid{};
        macMid.displayKey = "mac-mid"; macMid.isActive = true; macMid.isPrimary = true;
        macMid.boundsX = 0.0; macMid.boundsY = 0.0; macMid.boundsW = 2560.0; macMid.boundsH = 1440.0;
        macMid.orientedWidthMm = 597.0; macMid.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host"; winTopo.hostName = "Win"; winTopo.os = "windows";
        winTopo.activeDisplayCount = 2; winTopo.displays = { w1, w2 };
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host"; macTopo.hostName = "Mac"; macTopo.os = "macos";
        macTopo.activeDisplayCount = 1; macTopo.displays = { macMid };
        PeerProtocol::UnifiedWorkspaceLayout unified{};
        unified.v = 2; unified.updatedAtMs = 1000; unified.updatedByHostId = "win-host";
        unified.displays = {
            { "win-host", "windows", "Win", "win-left",  "", 0, "Win Left",  false, true,  0, 597.0, 336.0, 1920.0, 1080.0,    0.0, 0.0, "" },
            { "mac-host", "macos",   "Mac", "mac-mid",   "", 0, "Mac Mid",   false, true,  0, 597.0, 336.0, 2560.0, 1440.0,  597.0, 0.0, "" },
            { "win-host", "windows", "Win", "win-right", "", 0, "Win Right", false, false, 0, 597.0, 336.0, 1920.0, 1080.0, 1194.0, 0.0, "" },
        };

        SoftKvm::SoftKvmStateMachine macSm;
        SoftKvm::SoftKvmConfig mCfg{}; mCfg.enabled = true; mCfg.role = SoftKvm::KvmRole::Controlled;
        macSm.Configure(mCfg, "mac-host");
        macSm.UpdateUnifiedContext(true, macTopo, winTopo, unified);

        // 旧版主控端发来 2.0px 落点（左缘进入）-> 必须钳位至 6.0px 并仅保护 ("mac-mid", Left)
        SoftKvm::KvmCrossEnterMessage e11{};
        e11.sessionId = 11; e11.fromHostId = "win-host"; e11.targetDisplayKey = "mac-mid";
        e11.entryX = 2.0; e11.entryY = 720.0; e11.swapCmdCtrl = true; e11.tsMs = 1000;
        auto enterFx = macSm.OnRemoteCrossEnter(e11, 1000);
        EXPECT_TRUE(enterFx.warpLocalCursor.has_value());
        EXPECT_NEAR(enterFx.warpLocalCursor->first, 6.0, 0.1);
        EXPECT_TRUE(macSm.BounceGuard().active);
        EXPECT_EQ(macSm.BounceGuard().displayKey, "mac-mid");
        EXPECT_EQ(macSm.BounceGuard().enteredEdge, PeerLayout::AdjacencyEdge::Left);

        // 武装状态下 < 28ms 时：左缘被拦截，但对侧右缘绝不被拦截！
        SoftKvm::KvmInputBatch b11{}; b11.sessionId = 11; b11.batchFlags = SoftKvm::kBatchFlagCrossingArmedOnRemote;
        macSm.OnRemoteInputBatch(b11, 1005);
        EXPECT_TRUE(macSm.BounceGuard().Blocks("mac-mid", PeerLayout::AdjacencyEdge::Left, 1010));
        EXPECT_TRUE(!macSm.BounceGuard().Blocks("mac-mid", PeerLayout::AdjacencyEdge::Right, 1010));

        auto rightExitFx = macSm.OnLocalCursorAt(2559.0, 720.0, 10, 0, 1010, 1010);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_TRUE(rightExitFx.sendCrossEnter.has_value());
        EXPECT_EQ(rightExitFx.sendCrossEnter->targetDisplayKey, "win-right");
        EXPECT_NEAR(rightExitFx.sendCrossEnter->entryX, 1926.0, 0.5);

        // 主控端收到旧版 2px returnX (1922.0 on win-right Left edge) -> 钳位至 1926.0
        SoftKvm::SoftKvmStateMachine winSm;
        SoftKvm::SoftKvmConfig wCfg{}; wCfg.enabled = true; wCfg.role = SoftKvm::KvmRole::Controller;
        winSm.Configure(wCfg, "win-host");
        winSm.UpdateUnifiedContext(true, winTopo, macTopo, unified);
        winSm.ToggleCrossingMode(2000);
        auto outFx = winSm.OnLocalCursorAt(1919.0, 540.0, 8, 0, 2010, 2010);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::CrossedToPeer);
        SoftKvm::KvmCrossLeaveMessage legacyLeave{};
        legacyLeave.sessionId = outFx.sendCrossEnter->sessionId;
        legacyLeave.returnDisplayKey = "win-right";
        legacyLeave.returnX = 1922.0;
        legacyLeave.returnY = 540.0;
        legacyLeave.reason = "edge_return";
        auto legacyRet = winSm.OnRemoteCrossLeave(legacyLeave, 2050);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(legacyRet.warpLocalCursor.has_value());
        EXPECT_NEAR(legacyRet.warpLocalCursor->first, 1926.0, 0.1);
    }

    // 25. V6: emergency_reclaim 过期 sessionId 过滤 & m_requireTriggerReleaseAfterAbort
    void TestV6EmergencyReclaimStaleSessionFilterAndAbortLatch()
    {
        DualHostTestFixture f;
        f.winSm.ToggleCrossingMode(1000);
        auto c1 = f.winSm.OnLocalCursorAt(1919.0, 540.0, 10, 0, 1010, 1010);
        uint32_t sid1 = c1.sendCrossEnter->sessionId;
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::CrossedToPeer);

        // 返回后立刻开启新会话 #2
        SoftKvm::KvmCrossLeaveMessage l1{};
        l1.sessionId = sid1; l1.returnDisplayKey = "win-1"; l1.returnX = 1913.0; l1.returnY = 540.0; l1.reason = "edge_return";
        f.winSm.OnRemoteCrossLeave(l1, 1100);
        f.winSm.OnLocalCursorAt(1890.0, 540.0, -23, 0, 1130, 1130);
        auto c2 = f.winSm.OnLocalCursorAt(1919.0, 540.0, 29, 0, 1140, 1140);
        uint32_t sid2 = c2.sendCrossEnter->sessionId;
        EXPECT_TRUE(sid2 != sid1);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::CrossedToPeer);

        // 迟到的旧会话 #1 emergency_reclaim 必须被过滤忽略，不影响当前会话 #2
        auto staleFx = f.winSm.OnRemoteControlSync(SoftKvm::MakeEmergencyReclaimMessage(sid1), 1150);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_EQ(f.winSm.ActiveSessionId(), sid2);
        EXPECT_TRUE(!staleFx.setLocalCursorLocked.has_value());

        // 匹配当前会话 #2 的 emergency_reclaim -> 退回 Locked 并清除 toggleActive，再按 Toggle 恢复 ArmedLocal
        auto validFx = f.winSm.OnRemoteControlSync(SoftKvm::MakeEmergencyReclaimMessage(sid2), 1160);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(!f.winSm.IsCrossingToggleActive());
        EXPECT_TRUE(validFx.setLocalCursorLocked.has_value() && !(*validFx.setLocalCursorLocked));

        f.winSm.ToggleCrossingMode(1220);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::ArmedLocal);
    }

    // 26. V7: SetCalibrationFreeCross 免快捷键自由跨屏 + SyncCursorAnchor 锚点同步
    void TestV7CalibrationFreeCrossAndSyncCursorAnchor()
    {
        DualHostTestFixture f;
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(!f.winSm.IsEffectiveCrossingOpen());

        // 未开启 Toggle 时开启校准模式 -> IsEffectiveCrossingOpen() 为 true 并直入 ArmedLocal
        auto calOnFx = f.winSm.SetCalibrationFreeCross(true, 1000);
        EXPECT_TRUE(f.winSm.CalibrationFreeCross());
        EXPECT_TRUE(f.winSm.IsEffectiveCrossingOpen());
        EXPECT_TRUE(!f.winSm.IsCrossingToggleActive());
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(calOnFx.updatePortalVisual.has_value());
        EXPECT_EQ(calOnFx.updatePortalVisual->mode, SoftKvm::PortalVisualMode::ArmedJade);

        // 免快捷键直接跨出：校准期贴边阻尼墙吸收轻推 8px，推满 >= 36px (1.0x) 后跨出 -> CrossingArmedOnRemote == true
        auto dampedFx = f.winSm.OnLocalCursorAt(1919.0, 540.0, 8, 0, 1010, 1010);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(!dampedFx.sendCrossEnter.has_value());

        auto crossFx = f.winSm.OnLocalCursorAt(1919.0, 540.0, 32, 0, 1030, 1030);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(f.winSm.CrossingArmedOnRemote());
        EXPECT_TRUE(crossFx.sendCrossEnter.has_value());
        EXPECT_NEAR(crossFx.sendCrossEnter->entryX, 40.0, 0.01);

        // 跨回后因校准仍开启 -> 直入 ArmedLocal，且浅落点被钳位至校准期深落点 (40px)
        SoftKvm::KvmCrossLeaveMessage calLeave{};
        calLeave.sessionId = crossFx.sendCrossEnter->sessionId;
        calLeave.returnDisplayKey = "win-1";
        calLeave.returnX = 1913.0;
        calLeave.returnY = 540.0;
        calLeave.reason = "edge_return";
        auto retFx = f.winSm.OnRemoteCrossLeave(calLeave, 1100);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(retFx.warpLocalCursor.has_value());
        EXPECT_NEAR(retFx.warpLocalCursor->first, 1919.0 - 40.0, 0.01);

        // SyncCursorAnchor 同步到屏幕中央后，轻微移动绝不产生伪线段误跨
        f.winSm.SyncCursorAnchor(960.0, 540.0);
        auto safeMove = f.winSm.OnLocalCursorAt(965.0, 540.0, 5, 0, 1150, 1150);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(!safeMove.sendCrossEnter.has_value());

        // 关闭校准模式 -> 平滑退回 Locked + Hidden
        auto calOffFx = f.winSm.SetCalibrationFreeCross(false, 1200);
        EXPECT_TRUE(!f.winSm.CalibrationFreeCross());
        EXPECT_TRUE(!f.winSm.IsEffectiveCrossingOpen());
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(calOffFx.updatePortalVisual.has_value());
        EXPECT_EQ(calOffFx.updatePortalVisual->mode, SoftKvm::PortalVisualMode::Hidden);
    }

    // 27. V8: 拖拽态贴边防误跨阻尼（关闭 ±3px 轻触；紧贴 <=1px + 150ms 内外推 >=14px；内接缝 >=6px；LBUTTONUP 清零）
    void TestV8DragSeamHysteresisWallAndInnerSandwich()
    {
        // (a) 物理外边拖拽阻尼
        DualHostTestFixture f;
        f.winSm.ToggleCrossingMode(1000);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::ArmedLocal);

        // 距离右缘 2px (1917，在常规 ±3px 带内但 > 1.0px) 拖拽外推 -> 必须拦截！
        auto lightTouch = f.winSm.OnLocalCursorAt(1917.0, 540.0, 10, 0, 1010, 1010, /*isLocalDragging=*/true);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(!lightTouch.sendCrossEnter.has_value());

        // 紧贴右缘 (1919.0, <= 1.0px)：累计推 6 + 6 = 12px (< 14px) -> 仍拦截
        auto d1 = f.winSm.OnLocalCursorAt(1919.0, 540.0, 6, 0, 1020, 1020, true);
        EXPECT_TRUE(!d1.sendCrossEnter.has_value());
        auto d2 = f.winSm.OnLocalCursorAt(1919.0, 540.0, 6, 0, 1050, 1050, true);
        EXPECT_TRUE(!d2.sendCrossEnter.has_value());

        // 模拟 WM_LBUTTONUP 立即清零阻尼累计 -> 之后再推 6px (< 14px) 不应直接跨屏
        f.winSm.ResetLocalDragSeamHysteresis();
        auto d3 = f.winSm.OnLocalCursorAt(1919.0, 540.0, 6, 0, 1060, 1060, true);
        EXPECT_TRUE(!d3.sendCrossEnter.has_value());

        // 超出 150ms 窗口后旧累计失效：1060 -> 1220 (dt=160ms > 150ms) 推 10px (< 14px) -> 仍拦截
        auto d4 = f.winSm.OnLocalCursorAt(1919.0, 540.0, 10, 0, 1220, 1220, true);
        EXPECT_TRUE(!d4.sendCrossEnter.has_value());

        // 150ms 内再推 4px -> 累计 14.0px -> 正式跨屏！
        auto d5 = f.winSm.OnLocalCursorAt(1919.0, 540.0, 4, 0, 1260, 1260, true);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(d5.sendCrossEnter.has_value());

        // (b) 三明治夹心内接缝拖拽越界 >= 6.0px 门槛（含多帧慢速拖拽）
        PeerProtocol::PeerDisplayDescriptor w1{};
        w1.displayKey = "win-left"; w1.isActive = true; w1.isPrimary = true;
        w1.boundsX = 0.0; w1.boundsY = 0.0; w1.boundsW = 1920.0; w1.boundsH = 1080.0;
        w1.orientedWidthMm = 597.0; w1.orientedHeightMm = 336.0;
        PeerProtocol::PeerDisplayDescriptor w2{};
        w2.displayKey = "win-right"; w2.isActive = true;
        w2.boundsX = 1920.0; w2.boundsY = 0.0; w2.boundsW = 1920.0; w2.boundsH = 1080.0;
        w2.orientedWidthMm = 597.0; w2.orientedHeightMm = 336.0;
        PeerProtocol::PeerDisplayDescriptor macMid{};
        macMid.displayKey = "mac-mid"; macMid.isActive = true; macMid.isPrimary = true;
        macMid.boundsX = 0.0; macMid.boundsY = 0.0; macMid.boundsW = 2560.0; macMid.boundsH = 1440.0;
        macMid.orientedWidthMm = 597.0; macMid.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host"; winTopo.hostName = "Win"; winTopo.os = "windows";
        winTopo.activeDisplayCount = 2; winTopo.displays = { w1, w2 };
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host"; macTopo.hostName = "Mac"; macTopo.os = "macos";
        macTopo.activeDisplayCount = 1; macTopo.displays = { macMid };
        PeerProtocol::UnifiedWorkspaceLayout unified{};
        unified.v = 2; unified.updatedAtMs = 1000; unified.updatedByHostId = "win-host";
        unified.displays = {
            { "win-host", "windows", "Win", "win-left",  "", 0, "Win Left",  false, true,  0, 597.0, 336.0, 1920.0, 1080.0,    0.0, 0.0, "" },
            { "mac-host", "macos",   "Mac", "mac-mid",   "", 0, "Mac Mid",   false, true,  0, 597.0, 336.0, 2560.0, 1440.0,  597.0, 0.0, "" },
            { "win-host", "windows", "Win", "win-right", "", 0, "Win Right", false, false, 0, 597.0, 336.0, 1920.0, 1080.0, 1194.0, 0.0, "" },
        };

        SoftKvm::SoftKvmStateMachine sandSm;
        SoftKvm::SoftKvmConfig sCfg{}; sCfg.enabled = true; sCfg.role = SoftKvm::KvmRole::Controller;
        sandSm.Configure(sCfg, "win-host");
        sandSm.UpdateUnifiedContext(true, winTopo, macTopo, unified);
        EXPECT_TRUE(sandSm.Geometries()[0].isInternalLocalSeam);

        sandSm.ToggleCrossingMode(2000);
        sandSm.OnLocalCursorAt(1912.0, 500.0, 4, 0, 2010, 2010, true);
        // 越过 x=1920 仅 4px (1924.0 < 1926.0) -> 阻尼拦截
        auto innerSmall = sandSm.OnLocalCursorAt(1924.0, 500.0, 12, 0, 2020, 2020, true);
        EXPECT_EQ(sandSm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(!innerSmall.sendCrossEnter.has_value());
        // 150ms 内继续拖至 1926.0（越界 >= 6.0px）-> 精准跨入 mac-mid！
        auto innerPass = sandSm.OnLocalCursorAt(1926.0, 500.0, 2, 0, 2040, 2040, true);
        EXPECT_EQ(sandSm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(innerPass.sendCrossEnter.has_value());
        EXPECT_EQ(innerPass.sendCrossEnter->targetDisplayKey, "mac-mid");
        EXPECT_NEAR(innerPass.sendCrossEnter->entryX, 6.0, 0.5);
    }

    void TestV9DragCandidateCacheIdempotencyAndTop64StatCap()
    {
        namespace fs = std::filesystem;
        auto uniq = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        fs::path root = fs::temp_directory_path() / ("midisplay_w3_drag_test_" + uniq);
        fs::create_directories(root / "SubFolder");
        {
            std::ofstream f(root / "Manual.pdf", std::ios::binary);
            f << "PDF-1.7-test-payload";
        }

        // 1) 单文件 PDF 与单目录分类
        auto pdfCand = SoftKvm::BuildDragCandidateIndexFromPaths(101, { root / "Manual.pdf" }, 0x1234u);
        EXPECT_TRUE(pdfCand.valid);
        EXPECT_TRUE(pdfCand.probeCompleted);
        EXPECT_EQ(pdfCand.itemCount, 1);
        EXPECT_TRUE(!pdfCand.hasDirectories);
        EXPECT_EQ(pdfCand.knownBytes, static_cast<uint64_t>(20));
        EXPECT_EQ(pdfCand.iconKind, ClipboardSync::DragFileIconKind::Pdf);
        EXPECT_EQ(pdfCand.captureHwndValue, static_cast<uintptr_t>(0x1234u));

        auto dirCand = SoftKvm::BuildDragCandidateIndexFromPaths(102, { root / "SubFolder" }, 0x5678u);
        EXPECT_TRUE(dirCand.valid);
        EXPECT_TRUE(dirCand.hasDirectories);
        EXPECT_EQ(dirCand.iconKind, ClipboardSync::DragFileIconKind::Folder);

        // 2) 超过 64 项：仅对前 64 项执行非递归 stat，保留总 itemCount == 70 且归类 Multi
        std::vector<fs::path> manyPaths;
        manyPaths.reserve(70);
        for (int i = 0; i < 70; ++i)
        {
            fs::path p = root / ("item_" + std::to_string(i) + ".txt");
            if (i < 5)
            {
                std::ofstream f(p, std::ios::binary);
                f << "abc";
            }
            manyPaths.push_back(p);
        }
        auto multiCand = SoftKvm::BuildDragCandidateIndexFromPaths(103, manyPaths, 0x9ABCu);
        EXPECT_TRUE(multiCand.valid);
        EXPECT_EQ(multiCand.itemCount, 70);
        EXPECT_EQ(multiCand.topEntries.size(), SoftKvm::kMaxDragCandidateStatItems);
        EXPECT_EQ(multiCand.iconKind, ClipboardSync::DragFileIconKind::Multi);

        // 3) 同一拖拽手势反复按放快捷键 10 次：仅首次允许探测，后 9 次 O(1) 复用缓存，LBUTTONUP 静默清空
        SoftKvm::DragCandidateCache cache;
        int probeCount = 0;
        for (int press = 0; press < 10; ++press)
        {
            if (cache.MarkProbeSubmittedIfNew(103))
            {
                ++probeCount;
                EXPECT_TRUE(cache.StoreResult(multiCand));
            }
            auto hit = cache.GetIfMatches(103);
            EXPECT_TRUE(hit.has_value());
            EXPECT_EQ(hit->itemCount, 70);
            EXPECT_EQ(hit->iconKind, ClipboardSync::DragFileIconKind::Multi);
        }
        EXPECT_EQ(probeCount, 1);

        // 未跨屏 LBUTTONUP 静默销毁缓存
        cache.Invalidate();
        EXPECT_TRUE(!cache.HasValidCandidate(103));
        EXPECT_TRUE(!cache.GetIfMatches(103).has_value());
        EXPECT_EQ(cache.ProbedGestureId(), static_cast<uint64_t>(0));

        std::error_code ec;
        fs::remove_all(root, ec);
    }

    void TestV10DragBadgeTopRightPlacementAnd12DipClearance()
    {
        double const scales[] = { 1.0, 1.25, 1.5, 2.0 };
        struct MonitorBox { int l; int t; int r; int b; };
        MonitorBox const monitors[] = {
            { 0, 0, 1920, 1080 },
            { -1920, 0, 0, 1080 },
            { 0, 0, 3840, 2160 },
        };

        for (double scale : scales)
        {
            int const surfW = static_cast<int>(std::ceil(106.0 * scale));
            int const surfH = static_cast<int>(std::ceil(44.0 * scale));
            int const minClearPx = static_cast<int>(std::ceil(SoftKvm::kDragBadgeMinHotspotClearanceDip * scale));

            for (auto const& mon : monitors)
            {
                // 屏幕中央：严格锚定光标右上方 (cursorX + 18*scale, cursorY - surfH - 14*scale)
                int cx = (mon.l + mon.r) / 2;
                int cy = (mon.t + mon.b) / 2;
                auto centerRect = SoftKvm::ComputeArmedDragBadgeRect(
                    cx, cy, surfW, surfH, mon.l, mon.t, mon.r, mon.b, scale);
                EXPECT_EQ(centerRect.left, cx + static_cast<int>(std::lround(18.0 * scale)));
                EXPECT_EQ(centerRect.bottom, cy - static_cast<int>(std::lround(14.0 * scale)));
                EXPECT_TRUE(SoftKvm::ComputePointToHaloRectDistancePx(cx, cy, centerRect) >= static_cast<double>(minClearPx));

                // 四角 + 四边极端坐标：贴边翻转且永不裁切，同时严格满足 >= 12 DIP 热点净空
                int const xs[] = { mon.l, mon.l + 3, cx, mon.r - 4, mon.r - 1 };
                int const ys[] = { mon.t, mon.t + 3, cy, mon.b - 4, mon.b - 1 };
                for (int px : xs)
                {
                    for (int py : ys)
                    {
                        auto r = SoftKvm::ComputeArmedDragBadgeRect(
                            px, py, surfW, surfH, mon.l, mon.t, mon.r, mon.b, scale);
                        EXPECT_TRUE(r.left >= mon.l);
                        EXPECT_TRUE(r.top >= mon.t);
                        EXPECT_TRUE(r.right <= mon.r);
                        EXPECT_TRUE(r.bottom <= mon.b);
                        double dist = SoftKvm::ComputePointToHaloRectDistancePx(px, py, r);
                        EXPECT_TRUE(dist >= static_cast<double>(minClearPx));
                    }
                }
            }
        }
    }

    void TestV11DeferredSourceDragCancellationThreePathsAndSafetyAbort()
    {
        auto makeSession = [](std::string id, uint32_t sid) {
            SoftKvm::CrossedDragSessionState s{};
            s.active = true;
            s.dragId = std::move(id);
            s.token = "tok-" + s.dragId;
            s.kvmSessionId = sid;
            s.gestureId = 7;
            s.captureHwndValue = 0xBEEFu;
            s.parkedX = 1918;
            s.parkedY = 1;
            s.iconKind = ClipboardSync::DragFileIconKind::Pdf;
            s.itemCount = 1;
            return s;
        };

        // 路径 A：拖错拉回源端（不松左键、按住快捷键经 0x31 CrossLeave 返回）
        {
            SoftKvm::DeferredSourceDragCoordinator coord;
            coord.BeginCrossedDrag(makeSession("drag-a", 10));
            EXPECT_TRUE(coord.IsCrossedDragActive());
            auto d = coord.OnReturnedToSourceViaCrossLeave();
            EXPECT_EQ(d.kind, SoftKvm::DeferredDragTransitionKind::PathAReturnSource);
            EXPECT_TRUE(d.sendDragCancel);
            EXPECT_TRUE(!d.sendDragCommit);
            EXPECT_TRUE(d.revokeDragToken);
            EXPECT_TRUE(!d.runSafeSourceCancel); // 严禁取消源端 DoDragDrop！
            EXPECT_TRUE(d.preserveLocalLeftDrag);
            EXPECT_TRUE(!coord.IsCrossedDragActive());
            EXPECT_TRUE(!coord.ShouldConsumePhysicalLeftUp());
        }

        // 路径 B：跨入对端后松左键前先松开跨屏快捷键（反悔放弃）
        {
            SoftKvm::DeferredSourceDragCoordinator coord;
            coord.BeginCrossedDrag(makeSession("drag-b", 11));
            auto d = coord.OnTriggerReleasedWhileCrossed();
            EXPECT_EQ(d.kind, SoftKvm::DeferredDragTransitionKind::PathBTriggerAbort);
            EXPECT_TRUE(d.sendDragCancel);
            EXPECT_TRUE(d.revokeDragToken);
            EXPECT_TRUE(d.runSafeSourceCancel);
            EXPECT_EQ(d.captureHwndValue, static_cast<uintptr_t>(0xBEEFu));
            EXPECT_EQ(d.parkedX, 1918);
            EXPECT_EQ(d.parkedY, 1);
            EXPECT_TRUE(d.armConsumeSubsequentPhysicalLeftUp);
            EXPECT_TRUE(!coord.IsCrossedDragActive());
            EXPECT_TRUE(coord.ShouldConsumePhysicalLeftUp());
            // 吞掉后续真实物理左键松开一次后自动清零
            EXPECT_TRUE(coord.ConsumePendingPhysicalLeftUp());
            EXPECT_TRUE(!coord.ConsumePendingPhysicalLeftUp());
        }

        // 路径 C：跨入对端后按住快捷键松开左键（正式复制投放）
        {
            SoftKvm::DeferredSourceDragCoordinator coord;
            coord.BeginCrossedDrag(makeSession("drag-c", 12));
            auto d = coord.OnPhysicalLeftUpWhileCrossed();
            EXPECT_EQ(d.kind, SoftKvm::DeferredDragTransitionKind::PathCCommitDrop);
            EXPECT_TRUE(d.sendDragCommit);
            EXPECT_TRUE(!d.sendDragCancel);
            EXPECT_TRUE(!d.revokeDragToken); // 保留 m_dragFileToken 30s 供对端拉流
            EXPECT_TRUE(d.runSafeSourceCancel);
            EXPECT_TRUE(d.swallowPhysicalLeftUpNow);
            EXPECT_TRUE(!coord.IsCrossedDragActive());
            EXPECT_TRUE(!coord.ShouldConsumePhysicalLeftUp());
        }

        // 断连 / 3×Esc 安全兜底
        {
            SoftKvm::DeferredSourceDragCoordinator coord;
            coord.BeginCrossedDrag(makeSession("drag-abort", 13));
            auto d = coord.OnAbortOrDisconnect(/*physicalLeftStillHeld=*/true);
            EXPECT_EQ(d.kind, SoftKvm::DeferredDragTransitionKind::SafetyAbort);
            EXPECT_TRUE(d.sendDragCancel);
            EXPECT_TRUE(d.revokeDragToken);
            EXPECT_TRUE(d.runSafeSourceCancel);
            EXPECT_TRUE(coord.ShouldConsumePhysicalLeftUp());
            coord.ClearPendingLeftUpOnNewLeftDown();
            EXPECT_TRUE(!coord.ShouldConsumePhysicalLeftUp());
        }
    }

    // 31. 回归：竖屏相邻横屏严格忠于物理重叠段（不扩展为整边，翡翠绿导轨与跨屏热区同构，非重叠死区禁止跨入/跨回）
    void TestResolveUnifiedCrossingGeometriesPortraitNextToLandscapePreservesExactOverlapSeam()
    {
        PeerProtocol::PeerDisplayDescriptor winPort{};
        winPort.displayKey = "win-portrait-27";
        winPort.isActive = true;
        winPort.isPrimary = true;
        winPort.rotationDegrees = 90;
        winPort.boundsX = 0.0;
        winPort.boundsY = 0.0;
        winPort.boundsW = 2160.0;
        winPort.boundsH = 3840.0;
        winPort.pixelWidth = 2160;
        winPort.pixelHeight = 3840;
        winPort.orientedWidthMm = 336.0;
        winPort.orientedHeightMm = 597.0;

        PeerProtocol::PeerDisplayDescriptor macLand{};
        macLand.displayKey = "mac-land-27";
        macLand.isActive = true;
        macLand.isPrimary = false;
        macLand.boundsX = -2560.0;
        macLand.boundsY = -516.0;
        macLand.boundsW = 2560.0;
        macLand.boundsH = 1440.0;
        macLand.pixelWidth = 5120;
        macLand.pixelHeight = 2880;
        macLand.orientedWidthMm = 599.3;
        macLand.orientedHeightMm = 340.2;

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host";
        winTopo.os = "windows";
        winTopo.activeDisplayCount = 1;
        winTopo.displays = { winPort };

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host";
        macTopo.os = "macos";
        macTopo.activeDisplayCount = 1;
        macTopo.displays = { macLand };

        PeerProtocol::UnifiedWorkspaceLayout unified{};
        unified.v = 2;
        unified.updatedAtMs = 12345;
        unified.updatedByHostId = "mac-host";
        unified.displays = {
            { "win-host", "windows", "Win", "win-portrait-27", "XMI27B3", 1, "Win Portrait", false, true, 90, 336.0, 597.0, 2160.0, 3840.0, 0.0, -256.4, "" },
            { "mac-host", "macos", "Mac", "mac-land-27", "XMI27B3", 2, "Mac Landscape", false, false, 0, 599.3, 340.2, 2560.0, 1440.0, -599.3, -195.1, "" },
        };

        auto geoms = SoftKvm::ResolveUnifiedCrossingGeometries("win-host", winTopo, &macTopo, unified);
        EXPECT_EQ(geoms.size(), 1u);
        EXPECT_EQ(geoms[0].localExitEdge, PeerLayout::AdjacencyEdge::Left);
        // 真实物理重叠段 [-195.1 .. 145.1] mm 投影到 Win 竖屏 [0..3840] -> [394.3 .. 2582.5]（绝非 0..3840）
        EXPECT_NEAR(geoms[0].seam.anchorStartLogical, 394.3, 0.2);
        EXPECT_NEAR(geoms[0].seam.anchorEndLogical, 2582.5, 0.2);

        // 翡翠绿导轨长度严格等于物理重叠长度
        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.role = SoftKvm::KvmRole::Controller;
        sm.Configure(cfg, "win-host");
        sm.UpdateUnifiedContext(true, winTopo, macTopo, unified);

        auto armFx = sm.ToggleCrossingMode(1000);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(armFx.updatePortalVisual.has_value());
        EXPECT_EQ(armFx.updatePortalVisual->mode, SoftKvm::PortalVisualMode::ArmedJade);
        EXPECT_NEAR(armFx.updatePortalVisual->seamStartLogical, 394.3, 0.2);
        EXPECT_NEAR(armFx.updatePortalVisual->seamEndLogical, 2582.5, 0.2);

        // 非重叠死区 y_win = 100 / y_win = 3400 向左推边绝不触发 CrossEnter
        sm.OnLocalCursorAt(4.0, 100.0, -6, 0, 1010);
        auto topMissFx = sm.OnLocalCursorAt(0.0, 100.0, -10, 0, 1020);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(!topMissFx.sendCrossEnter.has_value());

        sm.OnLocalCursorAt(4.0, 3400.0, -6, 0, 1030);
        auto botMissFx = sm.OnLocalCursorAt(0.0, 3400.0, -10, 0, 1040);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(!botMissFx.sendCrossEnter.has_value());

        // 物理重叠区内 y_win = 1500 向左推边精准触发 CrossEnter
        sm.OnLocalCursorAt(4.0, 1500.0, -6, 0, 1050);
        auto hitFx = sm.OnLocalCursorAt(0.0, 1500.0, -10, 0, 1060);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(hitFx.sendCrossEnter.has_value());
        EXPECT_EQ(hitFx.sendCrossEnter->targetDisplayKey, "mac-land-27");

        // 入站合体（PooledLocalFocus）在非重叠死区 y_win = 100 / y_win = 3400 绝不触发跨屏
        sm.OnAbortOrDisconnect("test_reset");
        cfg.role = SoftKvm::KvmRole::Controlled;
        sm.Configure(cfg, "win-host");
        {
            SoftKvm::KvmCrossEnterMessage e{};
            e.sessionId = 77;
            e.fromHostId = "mac-host";
            e.targetDisplayKey = "win-portrait-27";
            e.entryX = 20.0;
            e.entryY = 1500.0;
            e.swapCmdCtrl = true;
            e.tsMs = 2000;
            sm.OnRemoteCrossEnter(e, 2000);
        }
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);
        sm.OnLocalCursorAt(20.0, 100.0, 0, 0, 2050, 2050);
        auto leaveTopMiss = sm.OnLocalCursorAt(0.0, 100.0, -10, 0, 2060, 2060);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(!leaveTopMiss.sendCrossEnter.has_value());

        sm.OnLocalCursorAt(20.0, 3400.0, 0, 0, 2070, 2070);
        auto leaveBotMiss = sm.OnLocalCursorAt(0.0, 3400.0, -10, 0, 2080, 2080);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(!leaveBotMiss.sendCrossEnter.has_value());
    }

    void TestCalibrationEscInterceptorAllStates()
    {
        using SoftKvm::CalibrationEscDecision;
        using SoftKvm::CalibrationEscInterceptor;

        CalibrationEscInterceptor interceptor{};
        EXPECT_TRUE(!interceptor.IsPendingUp(1000));

        // 1. 非校准态：ESC 与非 ESC 均放行
        EXPECT_EQ(interceptor.HandleKey(0x1Bu, true, false, false, false, 1000), CalibrationEscDecision::PassThrough);
        EXPECT_EQ(interceptor.HandleKey(0x1Bu, false, true, false, false, 1050), CalibrationEscDecision::PassThrough);
        EXPECT_EQ(interceptor.HandleKey(0x41u, true, false, false, false, 1060), CalibrationEscDecision::PassThrough);
        EXPECT_TRUE(!interceptor.IsPendingUp(1060));

        // 2. 校准态：非 ESC 放行
        EXPECT_EQ(interceptor.HandleKey(0x41u, true, false, false, true, 1100), CalibrationEscDecision::PassThrough);
        EXPECT_EQ(interceptor.HandleKey(0x41u, false, true, false, true, 1120), CalibrationEscDecision::PassThrough);
        EXPECT_TRUE(!interceptor.IsPendingUp(1120));

        // 3. 校准态按下 ESC：触发退出并置 pendingUp；随后 repeat / 重复按下均仅吞掉
        EXPECT_EQ(interceptor.HandleKey(0x1Bu, true, false, false, true, 2000), CalibrationEscDecision::SwallowAndExitCalibration);
        EXPECT_TRUE(interceptor.IsPendingUp(2000));
        EXPECT_EQ(interceptor.HandleKey(0x1Bu, true, false, true, true, 2040), CalibrationEscDecision::SwallowOnly);
        EXPECT_EQ(interceptor.HandleKey(0x1Bu, true, false, false, true, 2060), CalibrationEscDecision::SwallowOnly);

        // 4. 校准已退出（isCalibrationActive=false）但 pendingUp 仍激活：repeat 吞掉、非 ESC 放行、配对 keyUp 吞掉并刷新 Hook
        EXPECT_EQ(interceptor.HandleKey(0x1Bu, true, false, true, false, 2100), CalibrationEscDecision::SwallowOnly);
        EXPECT_EQ(interceptor.HandleKey(0x1Bu, true, false, false, false, 2120), CalibrationEscDecision::SwallowOnly);
        EXPECT_EQ(interceptor.HandleKey(0x41u, true, false, false, false, 2130), CalibrationEscDecision::PassThrough);
        EXPECT_TRUE(interceptor.IsPendingUp(2130));
        EXPECT_EQ(interceptor.HandleKey(0x1Bu, false, true, false, false, 2200), CalibrationEscDecision::SwallowAndRefreshHooks);
        EXPECT_TRUE(!interceptor.IsPendingUp(2200));

        // 5. 配对 keyUp 消费完毕后，再次按 ESC 恢复放行
        EXPECT_EQ(interceptor.HandleKey(0x1Bu, true, false, false, false, 2300), CalibrationEscDecision::PassThrough);

        // 6. 2000ms 超时自清：刚好 2000ms 仍有效，2001ms 自动失效放行
        EXPECT_EQ(interceptor.HandleKey(0x1Bu, true, false, false, true, 5000), CalibrationEscDecision::SwallowAndExitCalibration);
        EXPECT_TRUE(interceptor.IsPendingUp(7000));
        EXPECT_EQ(interceptor.HandleKey(0x1Bu, true, false, false, false, 7001), CalibrationEscDecision::PassThrough);
        EXPECT_TRUE(!interceptor.IsPendingUp(7001));

        // 7. IsPendingUp 超时自动清零 + Reset()
        EXPECT_EQ(interceptor.HandleKey(0x1Bu, true, false, false, true, 9000), CalibrationEscDecision::SwallowAndExitCalibration);
        EXPECT_TRUE(interceptor.IsPendingUp(11000));
        EXPECT_TRUE(!interceptor.IsPendingUp(11001));
        EXPECT_TRUE(!interceptor.pendingUp);

        EXPECT_EQ(interceptor.HandleKey(0x1Bu, true, false, false, true, 12000), CalibrationEscDecision::SwallowAndExitCalibration);
        EXPECT_EQ(interceptor.HandleKey(0x1Bu, false, true, false, true, 12050), CalibrationEscDecision::SwallowAndRefreshHooks);
        EXPECT_TRUE(!interceptor.IsPendingUp(12050));

        EXPECT_EQ(interceptor.HandleKey(0x1Bu, true, false, false, true, 13000), CalibrationEscDecision::SwallowAndExitCalibration);
        interceptor.Reset();
        EXPECT_TRUE(!interceptor.pendingUp);
        EXPECT_EQ(interceptor.armedAtMs, 0);
    }

    void TestPortalVisualStateMultiSeamPopulation()
    {
        // 本机 2 屏（左右并排）+ 对端 2 屏：
        // - mac-top 位于 win-left 正上方（Top 边横缝）
        // - mac-side 位于 win-right 右侧（Right 边竖缝）
        PeerProtocol::PeerDisplayDescriptor winLeft{};
        winLeft.displayKey = "win-left";
        winLeft.isActive = true;
        winLeft.isPrimary = true;
        winLeft.boundsX = 0.0;
        winLeft.boundsY = 0.0;
        winLeft.boundsW = 1920.0;
        winLeft.boundsH = 1080.0;
        winLeft.pixelWidth = 1920;
        winLeft.pixelHeight = 1080;
        winLeft.orientedWidthMm = 527.0;
        winLeft.orientedHeightMm = 296.0;

        PeerProtocol::PeerDisplayDescriptor winRight{};
        winRight.displayKey = "win-right";
        winRight.isActive = true;
        winRight.isPrimary = false;
        winRight.boundsX = 1920.0;
        winRight.boundsY = 0.0;
        winRight.boundsW = 1920.0;
        winRight.boundsH = 1080.0;
        winRight.pixelWidth = 1920;
        winRight.pixelHeight = 1080;
        winRight.orientedWidthMm = 527.0;
        winRight.orientedHeightMm = 296.0;

        PeerProtocol::PeerDisplayDescriptor macTop{};
        macTop.displayKey = "mac-top";
        macTop.isActive = true;
        macTop.isPrimary = true;
        macTop.boundsX = 0.0;
        macTop.boundsY = 0.0;
        macTop.boundsW = 1920.0;
        macTop.boundsH = 1080.0;
        macTop.pixelWidth = 1920;
        macTop.pixelHeight = 1080;
        macTop.orientedWidthMm = 527.0;
        macTop.orientedHeightMm = 296.0;

        PeerProtocol::PeerDisplayDescriptor macSide{};
        macSide.displayKey = "mac-side";
        macSide.isActive = true;
        macSide.isPrimary = false;
        macSide.boundsX = 1920.0;
        macSide.boundsY = 0.0;
        macSide.boundsW = 1920.0;
        macSide.boundsH = 1080.0;
        macSide.pixelWidth = 1920;
        macSide.pixelHeight = 1080;
        macSide.orientedWidthMm = 527.0;
        macSide.orientedHeightMm = 296.0;

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host";
        winTopo.os = "windows";
        winTopo.activeDisplayCount = 2;
        winTopo.displays = { winLeft, winRight };

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host";
        macTopo.os = "macos";
        macTopo.activeDisplayCount = 2;
        macTopo.displays = { macTop, macSide };

        PeerProtocol::UnifiedWorkspaceLayout unified{};
        unified.v = 2;
        unified.updatedAtMs = 99999;
        unified.updatedByHostId = "win-host";
        unified.displays = {
            { "win-host", "windows", "Win", "win-left",  "XMI1", 1, "Win Left",  false, true,  0, 527.0, 296.0, 1920.0, 1080.0,    0.0,    0.0, "" },
            { "win-host", "windows", "Win", "win-right", "XMI2", 2, "Win Right", false, false, 0, 527.0, 296.0, 1920.0, 1080.0,  527.0,    0.0, "" },
            { "mac-host", "macos",   "Mac", "mac-top",   "APP1", 3, "Mac Top",   false, true,  0, 527.0, 296.0, 1920.0, 1080.0,    0.0, -296.0, "" },
            { "mac-host", "macos",   "Mac", "mac-side",  "APP2", 4, "Mac Side",  false, false, 0, 527.0, 296.0, 1920.0, 1080.0, 1054.0,    0.0, "" },
        };

        // 1. 跨出（ArmedLocal）：seams 必须同时包含全部 2 条跨机可穿越缝，且主兼容字段指向光标所在屏
        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.role = SoftKvm::KvmRole::Controller;
        sm.Configure(cfg, "win-host");
        sm.UpdateUnifiedContext(true, winTopo, macTopo, unified);

        auto armFx = sm.ToggleCrossingMode(1000);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(armFx.updatePortalVisual.has_value());
        EXPECT_EQ(armFx.updatePortalVisual->mode, SoftKvm::PortalVisualMode::ArmedJade);
        EXPECT_TRUE(armFx.updatePortalVisual->showEdgeSeam);
        EXPECT_EQ(armFx.updatePortalVisual->seams.size(), 2u);
        // 确定性排序：win-left (x=0) 的 Top 缝在前，win-right (x=1920) 的 Right 缝在后
        EXPECT_EQ(armFx.updatePortalVisual->seams[0].displayBoundsX, 0);
        EXPECT_EQ(armFx.updatePortalVisual->seams[0].edge, PeerLayout::AdjacencyEdge::Top);
        EXPECT_NEAR(armFx.updatePortalVisual->seams[0].seamStartLogical, 0.0, 0.5);
        EXPECT_NEAR(armFx.updatePortalVisual->seams[0].seamEndLogical, 1920.0, 0.5);
        EXPECT_EQ(armFx.updatePortalVisual->seams[1].displayBoundsX, 1920);
        EXPECT_EQ(armFx.updatePortalVisual->seams[1].edge, PeerLayout::AdjacencyEdge::Right);
        EXPECT_NEAR(armFx.updatePortalVisual->seams[1].seamStartLogical, 0.0, 0.5);
        EXPECT_NEAR(armFx.updatePortalVisual->seams[1].seamEndLogical, 1080.0, 0.5);

        // 光标移动到右屏：单缝兼容主字段切至右屏，seams 仍完整保留全部 2 条缝
        auto moveRightFx = sm.OnLocalCursorAt(2500.0, 540.0, 10, 0, 1020, 1020);
        if (moveRightFx.updatePortalVisual.has_value())
        {
            EXPECT_EQ(moveRightFx.updatePortalVisual->seams.size(), 2u);
            EXPECT_EQ(moveRightFx.updatePortalVisual->seamEdge, PeerLayout::AdjacencyEdge::Right);
            EXPECT_NEAR(moveRightFx.updatePortalVisual->displayBoundsX, 1920.0, 0.5);
        }
        EXPECT_EQ(sm.LastVisual().seams.size(), 2u);
        EXPECT_EQ(sm.LastVisual().seamEdge, PeerLayout::AdjacencyEdge::Right);

        // 2. 跨入后（PooledLocalFocus）：seams 同样必须同时填充全部 2 条跨机缝
        sm.OnAbortOrDisconnect("test_reset");
        cfg.role = SoftKvm::KvmRole::Controlled;
        sm.Configure(cfg, "win-host");
        sm.UpdateUnifiedContext(true, winTopo, macTopo, unified);
        {
            SoftKvm::KvmCrossEnterMessage e{};
            e.sessionId = 88;
            e.fromHostId = "mac-host";
            e.targetDisplayKey = "win-left";
            e.entryX = 960.0;
            e.entryY = 200.0;
            e.swapCmdCtrl = true;
            e.tsMs = 2000;
            auto enterVisFx = sm.OnRemoteCrossEnter(e, 2000);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_TRUE(enterVisFx.updatePortalVisual.has_value());
            EXPECT_EQ(enterVisFx.updatePortalVisual->mode, SoftKvm::PortalVisualMode::ArmedJade);
            EXPECT_TRUE(enterVisFx.updatePortalVisual->showEdgeSeam);
            EXPECT_EQ(enterVisFx.updatePortalVisual->seams.size(), 2u);
            EXPECT_EQ(enterVisFx.updatePortalVisual->seams[0].edge, PeerLayout::AdjacencyEdge::Top);
            EXPECT_EQ(enterVisFx.updatePortalVisual->seams[1].edge, PeerLayout::AdjacencyEdge::Right);
        }

        SoftKvm::KvmInputBatch armedBatch{};
        armedBatch.sessionId = 88;
        armedBatch.batchFlags = SoftKvm::kBatchFlagKeepalive | SoftKvm::kBatchFlagCrossingArmedOnRemote;
        (void)sm.OnRemoteInputBatch(armedBatch, 2050);

        auto moveReturnFx = sm.OnLocalCursorAt(2400.0, 540.0, 5, 0, 2060, 2060);
        (void)moveReturnFx;
        EXPECT_EQ(sm.LastVisual().seams.size(), 2u);
        EXPECT_EQ(sm.LastVisual().seamEdge, PeerLayout::AdjacencyEdge::Right);
    }

    // 32. 受控端 ControlledByPeer 开启 isLocalDragging=true 时返回接缝执行拖拽滞回（1px 墙 + 14px/150ms）
    void TestControlledByPeerDragReturnSeamHysteresis()
    {
        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-disp";
        winDisp.isActive = true;
        winDisp.isPrimary = true;
        winDisp.boundsX = 0.0; winDisp.boundsY = 0.0; winDisp.boundsW = 1920.0; winDisp.boundsH = 1080.0;
        winDisp.orientedWidthMm = 531.0; winDisp.orientedHeightMm = 299.0;

        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-disp";
        macDisp.isActive = true;
        macDisp.isPrimary = true;
        macDisp.boundsX = 0.0; macDisp.boundsY = 0.0; macDisp.boundsW = 1920.0; macDisp.boundsH = 1080.0;
        macDisp.orientedWidthMm = 531.0; macDisp.orientedHeightMm = 299.0;

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host"; winTopo.os = "windows"; winTopo.activeDisplayCount = 1; winTopo.displays = { winDisp };
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1; macTopo.displays = { macDisp };

        // Mac 在 Win 左侧，Win 的 Left 边 (x=0) 为返回接缝
        PeerProtocol::SharedPeerLayout layout = PeerLayout::MakeDefaultLayout("mac-host", macDisp, "win-host", winDisp, 1000);

        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.role = SoftKvm::KvmRole::Controlled;
        sm.Configure(cfg, "win-host");
        sm.UpdateContext(true, winTopo, macTopo, layout);

        {
            SoftKvm::KvmCrossEnterMessage e{};
            e.sessionId = 55;
            e.fromHostId = "mac-host";
            e.targetDisplayKey = "win-disp";
            e.entryX = 500.0;
            e.entryY = 540.0;
            e.swapCmdCtrl = true;
            e.tsMs = 1000;
            sm.OnRemoteCrossEnter(e, 1000);
        }
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);
        {
            SoftKvm::KvmInputBatch b{};
            b.sessionId = 55;
            b.batchFlags = SoftKvm::kBatchFlagCrossingArmedOnRemote;
            sm.OnRemoteInputBatch(b, 1010);
        }
        EXPECT_TRUE(sm.CrossingArmedOnRemote());

        // 距离左边缘 2.5px (> 1px 墙容差) 时即便外推 20px，拖拽态绝不误触跨屏
        sm.OnLocalCursorAt(30.0, 540.0, -5, 0, 1020, 1020, /*isLocalDragging=*/true);
        auto farWall = sm.OnLocalCursorAt(2.5, 540.0, -20, 0, 1030, 1030, /*isLocalDragging=*/true);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(!farWall.sendCrossEnter.has_value());

        // 紧贴左边缘 (x=0.0) 外推仅 8px (< 14px 阈值) -> 阻尼拦截
        auto push1 = sm.OnLocalCursorAt(0.0, 540.0, -8, 0, 1050, 1050, /*isLocalDragging=*/true);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(!push1.sendCrossEnter.has_value());

        // 超过 150ms 窗口重置后再次小推 6px -> 仍不触发
        auto pushExpired = sm.OnLocalCursorAt(0.0, 540.0, -6, 0, 1250, 1250, /*isLocalDragging=*/true);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(!pushExpired.sendCrossEnter.has_value());

        // 150ms 内再推 9px（累计 6+9=15 >= 14px）-> 精准触发对称 0x30 跨屏
        auto push2 = sm.OnLocalCursorAt(0.0, 540.0, -9, 0, 1300, 1300, /*isLocalDragging=*/true);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_TRUE(push2.sendCrossEnter.has_value());
        EXPECT_EQ(push2.sendCrossEnter->targetDisplayKey, std::string("mac-disp"));
    }

    // 33. 反向拖拽受控源端挂起状态机：Path A / Path B / Path C / 30s 超时 / resume 1.5s 保护回退
    void TestSuspendedReverseSourceDragCoordinator()
    {
        auto makeState = [](std::string id, uint32_t sid) {
            SoftKvm::SuspendedReverseSourceDragState s{};
            s.dragId = std::move(id);
            s.kvmSessionId = sid;
            s.token = "tok-" + s.dragId;
            s.gestureId = 42;
            s.captureHwndValue = 0xCAFEu;
            s.parkedX = 1918;
            s.parkedY = 1;
            return s;
        };

        // Path A: resume_source -> 0x30 CrossEnter 无损恢复不取消
        {
            SoftKvm::SuspendedReverseSourceDragCoordinator coord;
            coord.BeginSuspended(makeState("rev-a", 10), 1000);
            EXPECT_TRUE(coord.IsActive());
            EXPECT_TRUE(!coord.IsAwaitingResumeCrossEnter());

            // 不匹配的 dragId 忽略
            auto wrong = coord.OnResumeSource("other-id", 1100);
            EXPECT_EQ(wrong.kind, SoftKvm::ReverseSourceDragActionKind::None);

            auto d1 = coord.OnResumeSource("rev-a", 1100);
            EXPECT_EQ(d1.kind, SoftKvm::ReverseSourceDragActionKind::AwaitResumeCrossEnter);
            EXPECT_TRUE(d1.revokeDragToken);
            EXPECT_TRUE(!d1.runSafeSourceCancel);
            EXPECT_TRUE(!d1.unparkCursor);
            EXPECT_TRUE(coord.IsActive());
            EXPECT_TRUE(coord.IsAwaitingResumeCrossEnter());

            // 1500ms 之内不超时
            auto noTimeout = coord.TickTimeout(2599);
            EXPECT_EQ(noTimeout.kind, SoftKvm::ReverseSourceDragActionKind::None);

            auto d2 = coord.OnCrossEnterAfterResume(11);
            EXPECT_EQ(d2.kind, SoftKvm::ReverseSourceDragActionKind::ResumeOnCrossEnter);
            EXPECT_TRUE(!d2.revokeDragToken);
            EXPECT_TRUE(d2.unparkCursor);
            EXPECT_TRUE(!d2.runSafeSourceCancel);
            EXPECT_TRUE(d2.restoreRemoteLeftDrag);
            EXPECT_TRUE(!d2.resetRemoteDragTracking);
            EXPECT_EQ(d2.kvmSessionId, 11u);
            EXPECT_EQ(d2.gestureId, static_cast<uint64_t>(42));
            EXPECT_TRUE(!coord.IsActive());
        }

        // Path A 保护回退：收到 resume_source 后 1500ms 未收到 0x30 或 0x30 被状态机拒绝 -> 自动安全取消（不重复吊销已吊销的 token）
        {
            SoftKvm::SuspendedReverseSourceDragCoordinator coord;
            coord.BeginSuspended(makeState("rev-a-timeout", 12), 2000);
            auto d1 = coord.OnResumeSource("rev-a-timeout", 2100);
            EXPECT_EQ(d1.kind, SoftKvm::ReverseSourceDragActionKind::AwaitResumeCrossEnter);
            auto dTimeout = coord.TickTimeout(2100 + SoftKvm::kReverseSourceResumeGraceMs);
            EXPECT_EQ(dTimeout.kind, SoftKvm::ReverseSourceDragActionKind::SafetyTimeoutOrDisconnect);
            EXPECT_TRUE(!dTimeout.revokeDragToken);
            EXPECT_TRUE(dTimeout.unparkCursor);
            EXPECT_TRUE(dTimeout.runSafeSourceCancel);
            EXPECT_TRUE(dTimeout.resetRemoteDragTracking);
            EXPECT_TRUE(!coord.IsActive());

            // 模拟 0x30 KvmCrossEnter 到达但 OnRemoteCrossEnter 拒绝进入 ControlledByPeer（如角色已切或禁用）
            coord.BeginSuspended(makeState("rev-a-reject", 12), 2200);
            auto d2 = coord.OnResumeSource("rev-a-reject", 2250);
            EXPECT_EQ(d2.kind, SoftKvm::ReverseSourceDragActionKind::AwaitResumeCrossEnter);
            EXPECT_TRUE(coord.IsAwaitingResumeCrossEnter());
            auto dRej = coord.OnSafetyTimeoutOrDisconnect();
            EXPECT_EQ(dRej.kind, SoftKvm::ReverseSourceDragActionKind::SafetyTimeoutOrDisconnect);
            EXPECT_TRUE(!dRej.revokeDragToken);
            EXPECT_TRUE(dRej.unparkCursor);
            EXPECT_TRUE(dRej.runSafeSourceCancel);
            EXPECT_TRUE(dRej.resetRemoteDragTracking);
            EXPECT_TRUE(!coord.IsActive());
        }

        // Path B: cancel -> 吊销 token + 解除停泊 + 安全取消
        {
            SoftKvm::SuspendedReverseSourceDragCoordinator coord;
            coord.BeginSuspended(makeState("rev-b", 13), 3000);
            auto d = coord.OnCancel("rev-b");
            EXPECT_EQ(d.kind, SoftKvm::ReverseSourceDragActionKind::Cancel);
            EXPECT_TRUE(d.revokeDragToken);
            EXPECT_TRUE(d.unparkCursor);
            EXPECT_TRUE(d.runSafeSourceCancel);
            EXPECT_TRUE(d.resetRemoteDragTracking);
            EXPECT_EQ(d.captureHwndValue, static_cast<uintptr_t>(0xCAFEu));
            EXPECT_TRUE(!coord.IsActive());
        }

        // Path C: commit_source_cancel -> 严禁吊销 token + 解除停泊 + 安全取消
        {
            SoftKvm::SuspendedReverseSourceDragCoordinator coord;
            coord.BeginSuspended(makeState("rev-c", 14), 4000);
            auto d = coord.OnCommitSourceCancel("rev-c");
            EXPECT_EQ(d.kind, SoftKvm::ReverseSourceDragActionKind::CommitSourceCancel);
            EXPECT_TRUE(!d.revokeDragToken);
            EXPECT_TRUE(d.unparkCursor);
            EXPECT_TRUE(d.runSafeSourceCancel);
            EXPECT_TRUE(d.resetRemoteDragTracking);
            EXPECT_TRUE(!coord.IsActive());
        }

        // 30s 安全超时 & 断连兜底
        {
            SoftKvm::SuspendedReverseSourceDragCoordinator coord;
            coord.BeginSuspended(makeState("rev-ttl", 15), 5000);
            EXPECT_EQ(coord.TickTimeout(5000 + SoftKvm::kReverseSourceSafetyTimeoutMs - 1).kind,
                SoftKvm::ReverseSourceDragActionKind::None);
            auto dExp = coord.TickTimeout(5000 + SoftKvm::kReverseSourceSafetyTimeoutMs);
            EXPECT_EQ(dExp.kind, SoftKvm::ReverseSourceDragActionKind::SafetyTimeoutOrDisconnect);
            EXPECT_TRUE(dExp.revokeDragToken);
            EXPECT_TRUE(dExp.unparkCursor);
            EXPECT_TRUE(dExp.runSafeSourceCancel);
            EXPECT_TRUE(!coord.IsActive());

            coord.BeginSuspended(makeState("rev-disc", 16), 6000);
            auto dDisc = coord.OnSafetyTimeoutOrDisconnect();
            EXPECT_EQ(dDisc.kind, SoftKvm::ReverseSourceDragActionKind::SafetyTimeoutOrDisconnect);
            EXPECT_TRUE(dDisc.revokeDragToken);
            EXPECT_TRUE(dDisc.runSafeSourceCancel);
            EXPECT_TRUE(!coord.IsActive());
        }
    }

    // 34. 主控端反向入站状态机：pending -> active、Path A/B/C、飞行中已松键回退与超时
    void TestReverseInboundDragCoordinator()
    {
        auto makeEnter = [](std::string id, uint32_t sid) {
            ClipboardSync::DragSessionSyncPayload p{};
            p.dragId = std::move(id);
            p.kvmSessionId = sid;
            p.action = "enter";
            p.originHostId = "mac-controlled";
            p.token = "tok-" + p.dragId;
            p.iconKind = ClipboardSync::DragFileIconKind::Pdf;
            p.itemCount = 2;
            p.items = { ClipboardSync::RemoteFileTopEntry{ "Doc.pdf", false, 1024 } };
            return p;
        };

        // 0) IsValidReverseInboundDragEnterPayload 边界校验：空 token / 空 items / 过期 sessionId 必须拒绝
        {
            auto good = makeEnter("in-valid", 20);
            EXPECT_TRUE(SoftKvm::IsValidReverseInboundDragEnterPayload(good, 20));
            auto goodZeroSid = good;
            goodZeroSid.kvmSessionId = 0;
            EXPECT_TRUE(SoftKvm::IsValidReverseInboundDragEnterPayload(goodZeroSid, 20));

            auto staleSid = good;
            staleSid.kvmSessionId = 19;
            EXPECT_TRUE(!SoftKvm::IsValidReverseInboundDragEnterPayload(staleSid, 20));

            auto noToken = good;
            noToken.token.clear();
            EXPECT_TRUE(!SoftKvm::IsValidReverseInboundDragEnterPayload(noToken, 20));

            auto noItems = good;
            noItems.items.clear();
            EXPECT_TRUE(!SoftKvm::IsValidReverseInboundDragEnterPayload(noItems, 20));

            auto wrongAction = good;
            wrongAction.action = "cancel";
            EXPECT_TRUE(!SoftKvm::IsValidReverseInboundDragEnterPayload(wrongAction, 20));
        }

        // 1) pending -> active -> Path C (WM_LBUTTONUP 投放)
        {
            SoftKvm::ReverseInboundDragCoordinator coord;
            coord.OnRemoteEnterWhileCrossed(makeEnter("in-c", 20), 1000);
            EXPECT_TRUE(coord.IsPending());
            EXPECT_TRUE(!coord.IsActive());

            auto act = coord.OnRemoteCrossLeave(/*triggerHeld=*/true, /*physicalLeftDown=*/true);
            EXPECT_EQ(act.kind, SoftKvm::ReverseInboundDragActionKind::Activated);
            EXPECT_TRUE(act.showDragBadge);
            EXPECT_TRUE(coord.IsActive());

            auto commit = coord.OnPhysicalLeftUp();
            EXPECT_EQ(commit.kind, SoftKvm::ReverseInboundDragActionKind::PathCCommitDrop);
            EXPECT_TRUE(commit.hideDragBadge);
            EXPECT_TRUE(commit.sendCommitSourceCancel);
            EXPECT_TRUE(commit.triggerDropReceive);
            EXPECT_TRUE(commit.swallowPhysicalLeftUpNow);
            EXPECT_TRUE(commit.payload.has_value());
            EXPECT_EQ(commit.payload->dragId, std::string("in-c"));
            EXPECT_TRUE(!coord.HasPendingOrActive());
            EXPECT_TRUE(!coord.ShouldConsumePhysicalLeftUp());
        }

        // 2) pending -> active -> Path B (提前松开触发键)
        {
            SoftKvm::ReverseInboundDragCoordinator coord;
            coord.OnRemoteEnterWhileCrossed(makeEnter("in-b", 21), 2000);
            auto act = coord.OnRemoteCrossLeave(true, true);
            EXPECT_EQ(act.kind, SoftKvm::ReverseInboundDragActionKind::Activated);

            auto cancel = coord.OnTriggerReleased();
            EXPECT_EQ(cancel.kind, SoftKvm::ReverseInboundDragActionKind::PathBTriggerCancel);
            EXPECT_TRUE(cancel.hideDragBadge);
            EXPECT_TRUE(cancel.sendDragCancel);
            EXPECT_TRUE(cancel.armConsumeSubsequentPhysicalLeftUp);
            EXPECT_TRUE(coord.ShouldConsumePhysicalLeftUp());
            EXPECT_TRUE(coord.ConsumePendingPhysicalLeftUp());
            EXPECT_TRUE(!coord.ConsumePendingPhysicalLeftUp());
        }

        // 3) pending -> active -> Path A (重新跨回 CrossedToPeer，发 resume_source)
        {
            SoftKvm::ReverseInboundDragCoordinator coord;
            coord.OnRemoteEnterWhileCrossed(makeEnter("in-a", 22), 3000);
            auto act = coord.OnRemoteCrossLeave(true, true);
            EXPECT_EQ(act.kind, SoftKvm::ReverseInboundDragActionKind::Activated);

            auto resume = coord.OnRecrossToPeer(23);
            EXPECT_EQ(resume.kind, SoftKvm::ReverseInboundDragActionKind::PathAResumeSource);
            EXPECT_TRUE(resume.hideDragBadge);
            EXPECT_TRUE(resume.sendResumeSource);
            EXPECT_TRUE(!resume.sendDragCancel);
            EXPECT_EQ(resume.kvmSessionId, 23u);
            EXPECT_TRUE(!coord.HasPendingOrActive());
            EXPECT_TRUE(!coord.ShouldConsumePhysicalLeftUp());
        }

        // 4) 飞行中已松开触发键或物理左键（或 0x31 退回 Locked 非 ArmedLocal）-> 立即回发 cancel；仅左键仍按住时才武装吞左键抬起
        {
            SoftKvm::ReverseInboundDragCoordinator coord;
            coord.OnRemoteEnterWhileCrossed(makeEnter("in-flight-1", 24), 4000);
            auto abort1 = coord.OnRemoteCrossLeave(/*triggerHeld=*/false, /*physicalLeftDown=*/true);
            EXPECT_EQ(abort1.kind, SoftKvm::ReverseInboundDragActionKind::AbortInFlight);
            EXPECT_TRUE(abort1.sendDragCancel);
            EXPECT_TRUE(abort1.armConsumeSubsequentPhysicalLeftUp);
            EXPECT_TRUE(coord.ShouldConsumePhysicalLeftUp());
            coord.ClearPendingLeftUpOnNewLeftDown();
            EXPECT_TRUE(!coord.ShouldConsumePhysicalLeftUp());

            coord.OnRemoteEnterWhileCrossed(makeEnter("in-flight-2", 25), 4500);
            auto abort2 = coord.OnRemoteCrossLeave(/*triggerHeld=*/true, /*physicalLeftDown=*/false);
            EXPECT_EQ(abort2.kind, SoftKvm::ReverseInboundDragActionKind::AbortInFlight);
            EXPECT_TRUE(abort2.sendDragCancel);
            EXPECT_TRUE(!abort2.armConsumeSubsequentPhysicalLeftUp);
            EXPECT_TRUE(!coord.ShouldConsumePhysicalLeftUp());
        }

        // 5) Pending 超时与对端取消
        {
            SoftKvm::ReverseInboundDragCoordinator coord;
            coord.OnRemoteEnterWhileCrossed(makeEnter("in-pend", 26), 5000);
            EXPECT_EQ(coord.TickPendingTimeout(6999).kind, SoftKvm::ReverseInboundDragActionKind::None);
            auto t = coord.TickPendingTimeout(7000);
            EXPECT_EQ(t.kind, SoftKvm::ReverseInboundDragActionKind::SafetyAbort);
            EXPECT_TRUE(t.sendDragCancel);
            EXPECT_TRUE(!coord.HasPendingOrActive());

            coord.OnRemoteEnterWhileCrossed(makeEnter("in-rc", 27), 8000);
            coord.OnRemoteCrossLeave(true, true);
            auto rc = coord.OnRemoteCancel("in-rc");
            EXPECT_EQ(rc.kind, SoftKvm::ReverseInboundDragActionKind::RemoteCanceled);
            EXPECT_TRUE(rc.hideDragBadge);
            EXPECT_TRUE(!coord.HasPendingOrActive());
        }
    }

    // 35. DragCandidateCache 未确认 OLE 允许有限重试，已确认非文件/文件永久锁存
    void TestDragCandidateCacheUnconfirmedRetryAndTerminalLatch()
    {
        // 1) 未确认 OLE (!oleCaptureConfirmed && !valid)：允许最多 3 次重试（总计 4 次），受移动 >=16px / >=80ms / 触发边沿门控
        {
            SoftKvm::DragCandidateCache cache;
            EXPECT_TRUE(cache.TryBeginProbe(201, 100, 100, 1000, /*triggerEdge=*/true));
            EXPECT_EQ(cache.AttemptCount(), 1u);
            // 探测进行中时防并发重复提交
            EXPECT_TRUE(!cache.TryBeginProbe(201, 200, 100, 1200, true));

            // 首次结果：未捕获到 CLIPBRDWNDCLASS（应用尚未进入 DoDragDrop）
            SoftKvm::LocalDragCandidateIndex unconfirmed{};
            unconfirmed.gestureId = 201;
            unconfirmed.probeCompleted = true;
            unconfirmed.oleCaptureConfirmed = false;
            unconfirmed.valid = false;
            EXPECT_TRUE(cache.StoreResult(unconfirmed));
            EXPECT_TRUE(!cache.IsTerminal());
            EXPECT_TRUE(!cache.HasValidCandidate(201));

            // 位移不足 16px 且时间不足 80ms 且非触发边沿 -> 节流不重试
            EXPECT_TRUE(!cache.TryBeginProbe(201, 105, 105, 1040, false));
            EXPECT_EQ(cache.AttemptCount(), 1u);

            // 重试 #1：位移 >= 16px 触发
            EXPECT_TRUE(cache.TryBeginProbe(201, 120, 100, 1050, false));
            EXPECT_EQ(cache.AttemptCount(), 2u);
            EXPECT_TRUE(cache.StoreResult(unconfirmed));

            // 重试 #2：时间 >= 80ms 触发
            EXPECT_TRUE(cache.TryBeginProbe(201, 121, 100, 1130, false));
            EXPECT_EQ(cache.AttemptCount(), 3u);
            EXPECT_TRUE(cache.StoreResult(unconfirmed));

            // 重试 #3：快捷键再次按下边沿触发
            EXPECT_TRUE(cache.TryBeginProbe(201, 121, 100, 1140, true));
            EXPECT_EQ(cache.AttemptCount(), 4u);
            EXPECT_TRUE(cache.StoreResult(unconfirmed));

            // 达到上限（1 初始 + 3 重试 = 4 次），绝不再探测
            EXPECT_TRUE(!cache.TryBeginProbe(201, 500, 500, 5000, true));
            EXPECT_EQ(cache.AttemptCount(), 4u);
        }

        // 2) 未确认 OLE 重试后命中有效文件 -> 永久锁存，后续 10× 按放快捷键 0 重复探测
        {
            SoftKvm::DragCandidateCache cache;
            EXPECT_TRUE(cache.TryBeginProbe(202, 100, 100, 1000, true));
            SoftKvm::LocalDragCandidateIndex unconfirmed{};
            unconfirmed.gestureId = 202;
            unconfirmed.probeCompleted = true;
            unconfirmed.oleCaptureConfirmed = false;
            unconfirmed.valid = false;
            EXPECT_TRUE(cache.StoreResult(unconfirmed));

            EXPECT_TRUE(cache.TryBeginProbe(202, 130, 100, 1030, false));
            auto validCand = SoftKvm::BuildDragCandidateIndexFromPaths(202, { std::filesystem::path("/tmp/doc.pdf") }, 0x1111u);
            EXPECT_TRUE(validCand.oleCaptureConfirmed);
            EXPECT_TRUE(validCand.valid);
            EXPECT_TRUE(cache.StoreResult(validCand));
            EXPECT_TRUE(cache.IsTerminal());
            EXPECT_TRUE(cache.HasValidCandidate(202));

            for (int i = 0; i < 10; ++i)
            {
                EXPECT_TRUE(!cache.TryBeginProbe(202, 200 + i * 30, 100, 2000 + static_cast<uint64_t>(i) * 100, true));
            }
            EXPECT_EQ(cache.AttemptCount(), 2u);
        }

        // 3) 已确认 OLE 但无文件（如纯文本拖拽，captureHwnd != 0, paths 空）-> 永久锁存 valid=false 不再重试
        {
            SoftKvm::DragCandidateCache cache;
            EXPECT_TRUE(cache.TryBeginProbe(203, 100, 100, 1000, true));
            auto nonFileOle = SoftKvm::BuildDragCandidateIndexFromPaths(203, {}, 0x2222u);
            EXPECT_TRUE(nonFileOle.oleCaptureConfirmed);
            EXPECT_TRUE(!nonFileOle.valid);
            EXPECT_TRUE(cache.StoreResult(nonFileOle));
            EXPECT_TRUE(cache.IsTerminal());
            EXPECT_TRUE(!cache.HasValidCandidate(203));
            EXPECT_TRUE(!cache.TryBeginProbe(203, 400, 400, 5000, true));
            EXPECT_EQ(cache.AttemptCount(), 1u);
        }
    }

    // 辅助构造器：竖屏 Win + 横屏 Mac + Mac 内置屏 拓扑与 UnifiedWorkspaceLayout
    struct ZeroDisplayScenarioFixture
    {
        PeerProtocol::PeerDisplayDescriptor winPortrait{};
        PeerProtocol::PeerDisplayDescriptor macLandscape{};
        PeerProtocol::PeerDisplayDescriptor macBuiltin{};
        PeerProtocol::PeerHostTopology winTopo{};
        PeerProtocol::PeerHostTopology macTopo{};
        PeerProtocol::UnifiedWorkspaceLayout unified{};

        ZeroDisplayScenarioFixture()
        {
            winPortrait.displayKey = "win-portrait";
            winPortrait.name = "Win Portrait";
            winPortrait.pnpId = "XMI27B3";
            winPortrait.serialNumber = 1001;
            winPortrait.smartMonitorId = "EA46C887";
            winPortrait.isActive = true;
            winPortrait.isPrimary = true;
            winPortrait.boundsX = 0.0;
            winPortrait.boundsY = 0.0;
            winPortrait.boundsW = 2160.0;
            winPortrait.boundsH = 3840.0;
            winPortrait.orientedWidthMm = 336.0;
            winPortrait.orientedHeightMm = 597.0;

            macLandscape.displayKey = "mac-landscape";
            macLandscape.name = "Mac Landscape";
            macLandscape.pnpId = "DELA1C2";
            macLandscape.serialNumber = 2002;
            macLandscape.isActive = true;
            macLandscape.isPrimary = true;
            macLandscape.boundsX = 0.0;
            macLandscape.boundsY = 0.0;
            macLandscape.boundsW = 2560.0;
            macLandscape.boundsH = 1440.0;
            macLandscape.orientedWidthMm = 597.0;
            macLandscape.orientedHeightMm = 336.0;

            macBuiltin.displayKey = "mac-builtin";
            macBuiltin.name = "Mac Builtin";
            macBuiltin.isActive = true;
            macBuiltin.isBuiltin = true;
            macBuiltin.boundsX = 2560.0;
            macBuiltin.boundsY = 0.0;
            macBuiltin.boundsW = 1512.0;
            macBuiltin.boundsH = 982.0;
            macBuiltin.orientedWidthMm = 302.0;
            macBuiltin.orientedHeightMm = 196.0;

            winTopo.hostId = "win-host";
            winTopo.os = "windows";
            winTopo.activeDisplayCount = 1;
            winTopo.displays = { winPortrait };

            macTopo.hostId = "mac-host";
            macTopo.os = "macos";
            macTopo.activeDisplayCount = 2;
            macTopo.displays = { macLandscape, macBuiltin };

            PeerProtocol::UnifiedDisplayPlacement pWin{};
            pWin.hostId = "win-host";
            pWin.hostOs = "windows";
            pWin.displayKey = winPortrait.displayKey;
            pWin.xMm = 0.0;
            pWin.yMm = 0.0;
            pWin.widthMm = 336.0;
            pWin.heightMm = 597.0;
            pWin.logicalW = 2160.0;
            pWin.logicalH = 3840.0;

            PeerProtocol::UnifiedDisplayPlacement pMac{};
            pMac.hostId = "mac-host";
            pMac.hostOs = "macos";
            pMac.displayKey = macLandscape.displayKey;
            pMac.xMm = 336.0;
            pMac.yMm = 130.5;
            pMac.widthMm = 597.0;
            pMac.heightMm = 336.0;
            pMac.logicalW = 2560.0;
            pMac.logicalH = 1440.0;

            unified.displays = { pWin, pMac };
        }
    };

    // 37. 受控端 ControlledByPeer 本机活跃屏归 0 -> 自动退回 Locked 并发送 emergency_reclaim
    void TestReconcileControlledByPeerZeroLocalDisplays()
    {
        ZeroDisplayScenarioFixture fix{};
        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.role = SoftKvm::KvmRole::Controlled;
        sm.Configure(cfg, "win-host");
        sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);
        EXPECT_TRUE(!sm.Geometries().empty());

        SoftKvm::KvmCrossEnterMessage enter{};
        enter.sessionId = 77;
        enter.fromHostId = "mac-host";
        enter.targetDisplayKey = fix.winPortrait.displayKey;
        enter.entryX = 2100.0;
        enter.entryY = 1920.0;
        enter.swapCmdCtrl = true;
        enter.tsMs = 1000;
        auto enterFx = sm.OnRemoteCrossEnter(enter, 1000);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_EQ(sm.ActiveSessionId(), 77u);
        EXPECT_TRUE(enterFx.warpLocalCursor.has_value());
        EXPECT_TRUE(enterFx.updatePortalVisual.has_value());
        EXPECT_EQ(enterFx.updatePortalVisual->mode, SoftKvm::PortalVisualMode::ArmedJade);

        // 对端发 keepalive 保活
        SoftKvm::KvmInputBatch armedBatch{};
        armedBatch.sessionId = 77;
        armedBatch.batchFlags = SoftKvm::kBatchFlagKeepalive | SoftKvm::kBatchFlagCrossingArmedOnRemote;
        (void)sm.OnRemoteInputBatch(armedBatch, 1050);
        EXPECT_TRUE(sm.CrossingArmedOnRemote());

        // 用户在 Windows 将唯一竖屏切给 Mac：防无头护栏保活 OS 屏，但 isActive = false & activeDisplayCount = 0
        fix.winTopo.displays[0].isActive = false;
        fix.winTopo.activeDisplayCount = 0;
        sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);
        EXPECT_TRUE(sm.Geometries().empty());

        auto fx = sm.ReconcileActiveTopology(1100);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
        EXPECT_EQ(sm.ActiveSessionId(), 0u);
        EXPECT_TRUE(!sm.CrossingArmedOnRemote());
        EXPECT_TRUE(fx.runLocalKeyUpSweep);
        EXPECT_TRUE(fx.sendControlSync.has_value());
        EXPECT_EQ(fx.sendControlSync->sessionId, 77u);
        EXPECT_EQ(fx.sendControlSync->action, std::string("emergency_reclaim"));
        EXPECT_TRUE(fx.updatePortalVisual.has_value());
        EXPECT_EQ(fx.updatePortalVisual->mode, SoftKvm::PortalVisualMode::Hidden);
    }

    // 38. 主控端 CrossedToPeer 对端活跃屏归 0 -> 自动收回本机控制权
    void TestReconcileCrossedToPeerZeroPeerDisplays()
    {
        ZeroDisplayScenarioFixture fix{};
        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.role = SoftKvm::KvmRole::Controller;
        sm.Configure(cfg, "win-host");
        sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);

        // 主控端经 Toggle + 推边跨入对端
        auto armFx = sm.ToggleCrossingMode(1000);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(armFx.updatePortalVisual.has_value());

        auto crossFx = sm.OnLocalCursorAt(2159.0, 1920.0, 20, 0, 1050, 1050, false);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
        uint32_t const sid = sm.ActiveSessionId();
        EXPECT_TRUE(sid != 0u);
        EXPECT_TRUE(crossFx.sendCrossEnter.has_value());

        // 对端全部屏幕熄灭/切走归 0
        for (auto& d : fix.macTopo.displays) d.isActive = false;
        fix.macTopo.activeDisplayCount = 0;
        sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);

        auto fx = sm.ReconcileActiveTopology(1200);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
        EXPECT_EQ(sm.ActiveSessionId(), 0u);
        EXPECT_TRUE(!sm.IsCrossingToggleActive());
        EXPECT_TRUE(fx.setLocalCursorLocked.has_value());
        EXPECT_TRUE(!(*fx.setLocalCursorLocked));
        EXPECT_TRUE(fx.sendKeyUpSweep.has_value());
        EXPECT_EQ(fx.sendKeyUpSweep->sessionId, sid);
        EXPECT_EQ(fx.sendKeyUpSweep->reason, std::string("peer_no_active_display"));
        EXPECT_TRUE(fx.sendControlSync.has_value());
        EXPECT_EQ(fx.sendControlSync->sessionId, sid);
        EXPECT_EQ(fx.sendControlSync->action, std::string("emergency_reclaim"));
        EXPECT_TRUE(fx.sendCrossingModeSync.has_value());
        EXPECT_TRUE(!fx.sendCrossingModeSync->crossingActive.value_or(true));
    }

    // 39. 主控端 CrossedToPeer 同物理屏全部回归本地（smartMonitorId 或 pnpId+serialNumber 重复）-> 自动收回
    void TestReconcileCrossedToPeerDuplicatePhysicalDisplays()
    {
        // Case A: smartMonitorId 大小写/空白不敏感命中
        {
            ZeroDisplayScenarioFixture fix{};
            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{};
            cfg.enabled = true;
            cfg.role = SoftKvm::KvmRole::Controller;
            sm.Configure(cfg, "win-host");
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);

            sm.ToggleCrossingMode(1000);
            sm.OnLocalCursorAt(2159.0, 1920.0, 20, 0, 1050, 1050, false);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
            uint32_t const sid = sm.ActiveSessionId();

            // 对端仅剩一块“假活跃”屏，与本地竖屏 smartMonitorId 相同（含大小写与首尾空格）
            PeerProtocol::PeerDisplayDescriptor ghostPeer = fix.macLandscape;
            ghostPeer.smartMonitorId = "  ea46c887 ";
            ghostPeer.pnpId = "OTHER99";
            ghostPeer.serialNumber = 0;
            ghostPeer.isActive = true;
            PeerProtocol::PeerHostTopology dupPeerTopo{};
            dupPeerTopo.hostId = "mac-host";
            dupPeerTopo.os = "macos";
            dupPeerTopo.activeDisplayCount = 1;
            dupPeerTopo.displays = { ghostPeer };

            EXPECT_TRUE(SoftKvm::IsSamePhysicalDisplay(fix.winPortrait, ghostPeer));
            EXPECT_TRUE(!SoftKvm::HasIndependentActivePeerDisplay(fix.winTopo, &dupPeerTopo));

            sm.UpdateUnifiedContext(true, fix.winTopo, dupPeerTopo, fix.unified);
            auto fx = sm.ReconcileActiveTopology(1200);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
            EXPECT_TRUE(fx.setLocalCursorLocked.has_value() && !(*fx.setLocalCursorLocked));
            EXPECT_TRUE(fx.sendKeyUpSweep.has_value());
            EXPECT_EQ(fx.sendKeyUpSweep->sessionId, sid);
            EXPECT_EQ(fx.sendKeyUpSweep->reason, std::string("peer_no_active_display"));
            EXPECT_TRUE(fx.sendControlSync.has_value());
            EXPECT_EQ(fx.sendControlSync->action, std::string("emergency_reclaim"));
        }

        // Case B: pnpId + 非零 serialNumber 重复（无 smartMonitorId）
        {
            ZeroDisplayScenarioFixture fix{};
            fix.winTopo.displays[0].smartMonitorId.clear();
            fix.winTopo.displays[0].pnpId = "DELA1C2";
            fix.winTopo.displays[0].serialNumber = 556677u;

            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{};
            cfg.enabled = true;
            cfg.role = SoftKvm::KvmRole::Controller;
            sm.Configure(cfg, "win-host");
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);

            sm.ToggleCrossingMode(1000);
            sm.OnLocalCursorAt(2159.0, 1920.0, 20, 0, 1050, 1050, false);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);

            PeerProtocol::PeerDisplayDescriptor dupDdc = fix.macLandscape;
            dupDdc.smartMonitorId.clear();
            dupDdc.pnpId = " dela1c2\t";
            dupDdc.serialNumber = 556677u;
            dupDdc.isActive = true;
            PeerProtocol::PeerHostTopology dupPeerTopo{};
            dupPeerTopo.hostId = "mac-host";
            dupPeerTopo.os = "macos";
            dupPeerTopo.activeDisplayCount = 1;
            dupPeerTopo.displays = { dupDdc };

            EXPECT_TRUE(SoftKvm::IsSamePhysicalDisplay(fix.winTopo.displays[0], dupDdc));
            EXPECT_TRUE(!SoftKvm::HasIndependentActivePeerDisplay(fix.winTopo, &dupPeerTopo));

            // 负例：serialNumber == 0 且无 smartMonitorId 时绝不误判为同一物理屏（兼容双 XMI27B3）
            PeerProtocol::PeerDisplayDescriptor zeroSerialLocal = fix.winTopo.displays[0];
            PeerProtocol::PeerDisplayDescriptor zeroSerialPeer = dupDdc;
            zeroSerialLocal.serialNumber = 0;
            zeroSerialPeer.serialNumber = 0;
            EXPECT_TRUE(!SoftKvm::IsSamePhysicalDisplay(zeroSerialLocal, zeroSerialPeer));

            sm.UpdateUnifiedContext(true, fix.winTopo, dupPeerTopo, fix.unified);
            auto fx = sm.ReconcileActiveTopology(1250);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
            EXPECT_TRUE(fx.setLocalCursorLocked.has_value() && !(*fx.setLocalCursorLocked));
            EXPECT_TRUE(fx.sendKeyUpSweep.has_value());
            EXPECT_EQ(fx.sendKeyUpSweep->reason, std::string("peer_no_active_display"));
            EXPECT_TRUE(fx.sendControlSync.has_value());
            EXPECT_EQ(fx.sendControlSync->action, std::string("emergency_reclaim"));
        }
    }

    // 40. 主控端 CrossedToPeer 本机 0 屏但对端仍有活跃屏 -> ReconcileActiveTopology 保持 CrossedToPeer
    void TestReconcileCrossedToPeerZeroLocalDisplayStaysCrossed()
    {
        ZeroDisplayScenarioFixture fix{};
        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.role = SoftKvm::KvmRole::Controller;
        sm.Configure(cfg, "win-host");
        sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);

        sm.ToggleCrossingMode(1000);
        sm.OnLocalCursorAt(2159.0, 1920.0, 20, 0, 1050, 1050, false);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
        uint32_t const sid = sm.ActiveSessionId();

        // 本机所有屏切给对端归 0，对端仍有活跃屏（包含同物理屏已切去对端的情况，本机 isActive=false 故不命中 ownedByLocal）
        fix.winTopo.displays[0].isActive = false;
        fix.winTopo.activeDisplayCount = 0;
        fix.macTopo.displays.push_back(fix.winPortrait);
        fix.macTopo.displays.back().displayKey = "mac-taken-portrait";
        fix.macTopo.displays.back().isActive = true;
        fix.macTopo.activeDisplayCount = 3;

        EXPECT_TRUE(SoftKvm::HasIndependentActivePeerDisplay(fix.winTopo, &fix.macTopo));

        sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);
        EXPECT_TRUE(sm.Geometries().empty());

        auto fx = sm.ReconcileActiveTopology(1200);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_EQ(sm.ActiveSessionId(), sid);
        EXPECT_TRUE(!fx.setLocalCursorLocked.has_value());
        EXPECT_TRUE(!fx.sendKeyUpSweep.has_value());
        EXPECT_TRUE(!fx.sendControlSync.has_value());
    }

    // 41. 反向角色 OnLocalSwitchedDisplayToPeer 在本机 0 活跃屏（m_geometry.valid == false）下的切源跟随与强制移交
    void TestOnLocalSwitchedDisplayToPeerZeroLocalDisplay()
    {
        ZeroDisplayScenarioFixture fix{};
        // 本机已 0 活跃屏 -> m_geometry.valid == false
        fix.winTopo.displays[0].isActive = false;
        fix.winTopo.activeDisplayCount = 0;

        // 41a. followFocusOnInputSwitch == true + 指定目标对端活跃屏
        {
            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{};
            cfg.enabled = true;
            cfg.role = SoftKvm::KvmRole::Controller;
            cfg.followFocusOnInputSwitch = true;
            sm.Configure(cfg, "win-host");
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);
            EXPECT_TRUE(!sm.Geometry().valid);

            auto fx = sm.OnLocalSwitchedDisplayToPeer(2000, "mac-builtin", false);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
            EXPECT_TRUE(fx.setLocalCursorLocked.has_value() && *fx.setLocalCursorLocked);
            EXPECT_TRUE(fx.sendCrossEnter.has_value());
            EXPECT_EQ(fx.sendCrossEnter->targetDisplayKey, std::string("mac-builtin"));
            EXPECT_NEAR(fx.sendCrossEnter->entryX, 2560.0 + 1512.0 * 0.5, 0.01);
            EXPECT_NEAR(fx.sendCrossEnter->entryY, 982.0 * 0.5, 0.01);
        }

        // 41b. followFocusOnInputSwitch == true + 空 targetDisplayKey -> 回退到默认首块对端活跃屏中心
        {
            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{};
            cfg.enabled = true;
            cfg.role = SoftKvm::KvmRole::Controller;
            cfg.followFocusOnInputSwitch = true;
            sm.Configure(cfg, "win-host");
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);
            EXPECT_TRUE(!sm.Geometry().valid);

            auto fx = sm.OnLocalSwitchedDisplayToPeer(2100);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
            EXPECT_TRUE(fx.sendCrossEnter.has_value());
            EXPECT_EQ(fx.sendCrossEnter->targetDisplayKey, std::string("mac-landscape"));
            EXPECT_NEAR(fx.sendCrossEnter->entryX, 1280.0, 0.01);
            EXPECT_NEAR(fx.sendCrossEnter->entryY, 720.0, 0.01);
        }

        // 41c. followFocusOnInputSwitch == false && forceHandoff == false -> 保旧语义不触发
        {
            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{};
            cfg.enabled = true;
            cfg.role = SoftKvm::KvmRole::Controller;
            cfg.followFocusOnInputSwitch = false;
            sm.Configure(cfg, "win-host");
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);

            auto fx = sm.OnLocalSwitchedDisplayToPeer(2200, "mac-landscape", false);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
            EXPECT_TRUE(!fx.sendCrossEnter.has_value());
            EXPECT_TRUE(!fx.setLocalCursorLocked.has_value());
        }

        // 41d. followFocusOnInputSwitch == false && forceHandoff == true（零本地屏防盲控）-> 成功进入 CrossedToPeer
        {
            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{};
            cfg.enabled = true;
            cfg.role = SoftKvm::KvmRole::Controller;
            cfg.followFocusOnInputSwitch = false;
            sm.Configure(cfg, "win-host");
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);

            auto fx = sm.OnLocalSwitchedDisplayToPeer(2300, "mac-landscape", true);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
            EXPECT_TRUE(fx.setLocalCursorLocked.has_value() && *fx.setLocalCursorLocked);
            EXPECT_TRUE(fx.sendCrossEnter.has_value());
            EXPECT_EQ(fx.sendCrossEnter->targetDisplayKey, std::string("mac-landscape"));
            EXPECT_NEAR(fx.sendCrossEnter->entryX, 1280.0, 0.01);
            EXPECT_NEAR(fx.sendCrossEnter->entryY, 720.0, 0.01);
        }

        // 41e. Symmetric v2 去角色化：无论旧 role 字段是什么，双端均可对称触发切源焦点移交！
        {
            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{};
            cfg.enabled = true;
            cfg.role = SoftKvm::KvmRole::Controlled;
            cfg.followFocusOnInputSwitch = true;
            sm.Configure(cfg, "win-host");
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);

            auto fx = sm.OnLocalSwitchedDisplayToPeer(2400, "mac-landscape", true);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_TRUE(fx.sendCrossEnter.has_value());
        }
    }

    // 42. ArmedLocal 对端活跃屏归 0 -> 降级 Locked(Hidden) 并清零 toggleActive / 通知对端
    void TestReconcileArmedLocalZeroPeerDisplays()
    {
        // 42a. Toggle 开启态 -> 降级 Locked + Hidden + crossing_mode_sync(false)
        {
            ZeroDisplayScenarioFixture fix{};
            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{};
            cfg.enabled = true;
            cfg.role = SoftKvm::KvmRole::Controller;
            sm.Configure(cfg, "win-host");
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);

            sm.ToggleCrossingMode(1000);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
            EXPECT_TRUE(sm.IsCrossingToggleActive());

            for (auto& d : fix.macTopo.displays) d.isActive = false;
            fix.macTopo.activeDisplayCount = 0;
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);

            auto fx = sm.ReconcileActiveTopology(1100);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
            EXPECT_TRUE(!sm.IsCrossingToggleActive());
            EXPECT_TRUE(fx.updatePortalVisual.has_value());
            EXPECT_EQ(fx.updatePortalVisual->mode, SoftKvm::PortalVisualMode::Hidden);
            EXPECT_TRUE(fx.sendControlSync.has_value());
            EXPECT_EQ(fx.sendControlSync->action, std::string("crossing_mode_sync"));
            EXPECT_TRUE(!fx.sendControlSync->crossingActive.value_or(true));
        }

        // 42b. 校准自由跨屏进入 ArmedLocal -> Locked + Hidden
        {
            ZeroDisplayScenarioFixture fix{};
            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{};
            cfg.enabled = true;
            cfg.role = SoftKvm::KvmRole::Controller;
            sm.Configure(cfg, "win-host");
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);

            sm.SetCalibrationFreeCross(true, 1000);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);

            for (auto& d : fix.macTopo.displays) d.isActive = false;
            fix.macTopo.activeDisplayCount = 0;
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);

            auto fx = sm.ReconcileActiveTopology(1100);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
            EXPECT_TRUE(fx.updatePortalVisual.has_value());
            EXPECT_EQ(fx.updatePortalVisual->mode, SoftKvm::PortalVisualMode::Hidden);
        }
    }

    // 43. P1-1 回归：同物理屏（smartMonitorId 或 pnpId+serialNumber）双边均报 isActive=true 时，Toggle 门禁拒绝为 NoActivePeerDisplay，且 OnRemoteCrossLeave 不重入 ArmedLocal
    void TestP1_1EntryGateBlocksDuplicatePhysicalDisplay()
    {
        // Case A: 同 smartMonitorId
        {
            ZeroDisplayScenarioFixture fix{};
            PeerProtocol::PeerDisplayDescriptor dupPeer = fix.macLandscape;
            dupPeer.smartMonitorId = "ea46c887"; // 与 winPortrait "EA46C887" 相同
            PeerProtocol::PeerHostTopology dupPeerTopo{};
            dupPeerTopo.hostId = "mac-host";
            dupPeerTopo.os = "macos";
            dupPeerTopo.activeDisplayCount = 1;
            dupPeerTopo.displays = { dupPeer };

            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{};
            cfg.enabled = true;
            cfg.role = SoftKvm::KvmRole::Controller;
            sm.Configure(cfg, "win-host");
            sm.UpdateUnifiedContext(true, fix.winTopo, dupPeerTopo, fix.unified);
            // 即便统一布局里残留了相切边缝（m_geometry.valid == true），门禁仍必须拦截
            EXPECT_TRUE(sm.Geometry().valid);

            auto fx = sm.ToggleCrossingMode(1000);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
            EXPECT_TRUE(!sm.IsCrossingToggleActive());
            EXPECT_EQ(fx.toggleRejectReason, SoftKvm::ToggleRejectReason::NoActivePeerDisplay);
        }

        // Case B: 同 pnpId + 非零 serialNumber（非智能 DDC/DP 屏），含 OnRemoteCrossLeave 门禁校验
        {
            ZeroDisplayScenarioFixture fix{};
            fix.winTopo.displays[0].smartMonitorId.clear();
            fix.winTopo.displays[0].pnpId = "DELA1C2";
            fix.winTopo.displays[0].serialNumber = 778899u;

            PeerProtocol::PeerDisplayDescriptor dupPeer = fix.macLandscape;
            dupPeer.smartMonitorId.clear();
            dupPeer.pnpId = "dela1c2";
            dupPeer.serialNumber = 778899u;
            PeerProtocol::PeerHostTopology dupPeerTopo{};
            dupPeerTopo.hostId = "mac-host";
            dupPeerTopo.os = "macos";
            dupPeerTopo.activeDisplayCount = 1;
            dupPeerTopo.displays = { dupPeer };

            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{};
            cfg.enabled = true;
            cfg.role = SoftKvm::KvmRole::Controller;
            sm.Configure(cfg, "win-host");

            // 先以独立屏进入 CrossedToPeer，随后对端拓扑变为仅含重复物理屏，再收到 CrossLeave：绝不能重入 ArmedLocal
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);
            sm.ToggleCrossingMode(1000);
            sm.OnLocalCursorAt(2159.0, 1920.0, 20, 0, 1050, 1050, false);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
            uint32_t const sid = sm.ActiveSessionId();

            sm.UpdateUnifiedContext(true, fix.winTopo, dupPeerTopo, fix.unified);
            SoftKvm::KvmCrossLeaveMessage leave{};
            leave.sessionId = sid;
            leave.returnDisplayKey = fix.winPortrait.displayKey;
            leave.returnX = 2150.0;
            leave.returnY = 1920.0;
            leave.reason = "edge_return";
            auto leaveFx = sm.OnRemoteCrossLeave(leave, 1100);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
            EXPECT_TRUE(!sm.IsCrossingToggleActive());
            EXPECT_TRUE(leaveFx.setLocalCursorLocked.has_value() && !(*leaveFx.setLocalCursorLocked));

            // 再次按 Toggle -> 立即被门禁拦截为 NoActivePeerDisplay
            auto trigFx = sm.ToggleCrossingMode(1200);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
            EXPECT_EQ(trigFx.toggleRejectReason, SoftKvm::ToggleRejectReason::NoActivePeerDisplay);
        }
    }

    // 44. P1-2 回归：单共享屏切源时对端暂为 0 屏 -> 3s 待决移交窗口 -> 对端上线自动 CrossedToPeer，超时或切回本地不误触
    void TestP1_2PendingSwitchFocusHandoffWindow()
    {
        // 44a. 单共享屏切源：切源瞬间对端 0 屏暂存待决 -> 800ms 后对端上线 1 屏 -> ReconcileActiveTopology 自动进入 CrossedToPeer
        {
            ZeroDisplayScenarioFixture fix{};
            fix.winTopo.displays[0].isActive = false;
            fix.winTopo.activeDisplayCount = 0;

            PeerProtocol::PeerHostTopology emptyPeer{};
            emptyPeer.hostId = "mac-host";
            emptyPeer.os = "macos";
            emptyPeer.activeDisplayCount = 0;

            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{};
            cfg.enabled = true;
            cfg.role = SoftKvm::KvmRole::Controller;
            cfg.followFocusOnInputSwitch = false; // 零本地屏通过 forceHandoff 触发
            sm.Configure(cfg, "win-host");
            sm.UpdateUnifiedContext(true, fix.winTopo, emptyPeer, fix.unified);

            auto firstFx = sm.OnLocalSwitchedDisplayToPeer(1700000001000LL, "mac-shared-portrait", true, 1000);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
            EXPECT_TRUE(!firstFx.sendCrossEnter.has_value());
            EXPECT_TRUE(sm.HasPendingSwitchHandoff());

            // 800ms 后对端枚举到该共享屏并上报活跃
            PeerProtocol::PeerDisplayDescriptor peerShared = fix.winPortrait;
            peerShared.displayKey = "mac-shared-portrait";
            peerShared.isActive = true;
            peerShared.boundsX = 0.0;
            peerShared.boundsY = 0.0;
            peerShared.boundsW = 1440.0;
            peerShared.boundsH = 2560.0;
            PeerProtocol::PeerHostTopology peerOnline{};
            peerOnline.hostId = "mac-host";
            peerOnline.os = "macos";
            peerOnline.activeDisplayCount = 1;
            peerOnline.displays = { peerShared };

            sm.UpdateUnifiedContext(true, fix.winTopo, peerOnline, fix.unified);
            auto recFx = sm.ReconcileActiveTopology(1800, 1700000001800LL);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
            EXPECT_TRUE(!sm.HasPendingSwitchHandoff());
            EXPECT_TRUE(recFx.setLocalCursorLocked.has_value() && *recFx.setLocalCursorLocked);
            EXPECT_TRUE(recFx.sendCrossEnter.has_value());
            EXPECT_EQ(recFx.sendCrossEnter->targetDisplayKey, std::string("mac-shared-portrait"));
            EXPECT_NEAR(recFx.sendCrossEnter->entryX, 720.0, 0.01);
            EXPECT_NEAR(recFx.sendCrossEnter->entryY, 1280.0, 0.01);
            EXPECT_EQ(recFx.sendCrossEnter->tsMs, 1700000001800LL);
        }

        // 44b. 超过 3000ms 超时窗口 -> 丢弃待决移交，不误触 CrossedToPeer
        {
            ZeroDisplayScenarioFixture fix{};
            fix.winTopo.displays[0].isActive = false;
            fix.winTopo.activeDisplayCount = 0;

            PeerProtocol::PeerHostTopology emptyPeer{};
            emptyPeer.hostId = "mac-host";
            emptyPeer.os = "macos";
            emptyPeer.activeDisplayCount = 0;

            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{};
            cfg.enabled = true;
            cfg.role = SoftKvm::KvmRole::Controller;
            cfg.followFocusOnInputSwitch = true;
            sm.Configure(cfg, "win-host");
            sm.UpdateUnifiedContext(true, fix.winTopo, emptyPeer, fix.unified);

            sm.OnLocalSwitchedDisplayToPeer(1700000001000LL, "mac-landscape", true, 1000);
            EXPECT_TRUE(sm.HasPendingSwitchHandoff());

            // 3001ms 后对端才上线 -> 已超时必须丢弃
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);
            auto recFx = sm.ReconcileActiveTopology(4001, 1700000004001LL);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
            EXPECT_TRUE(!sm.HasPendingSwitchHandoff());
            EXPECT_TRUE(!recFx.sendCrossEnter.has_value());
        }

        // 44c. followFocusOnInputSwitch == false 时，若在待决期间本机已有活跃屏（如用户切回），清空待决不强制移交
        {
            ZeroDisplayScenarioFixture fix{};
            fix.winTopo.displays[0].isActive = false;
            fix.winTopo.activeDisplayCount = 0;

            PeerProtocol::PeerHostTopology emptyPeer{};
            emptyPeer.hostId = "mac-host";
            emptyPeer.os = "macos";
            emptyPeer.activeDisplayCount = 0;

            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{};
            cfg.enabled = true;
            cfg.role = SoftKvm::KvmRole::Controller;
            cfg.followFocusOnInputSwitch = false;
            sm.Configure(cfg, "win-host");
            sm.UpdateUnifiedContext(true, fix.winTopo, emptyPeer, fix.unified);

            sm.OnLocalSwitchedDisplayToPeer(1700000001000LL, "mac-landscape", true, 1000);
            EXPECT_TRUE(sm.HasPendingSwitchHandoff());

            // 本机恢复活跃屏且对端同时有独立活跃屏 -> 因未开启切源跟随，取消 forceHandoff 待决
            fix.winTopo.displays[0].isActive = true;
            fix.winTopo.activeDisplayCount = 1;
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);
            auto recFx = sm.ReconcileActiveTopology(1500, 1700000001500LL);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
            EXPECT_TRUE(!sm.HasPendingSwitchHandoff());
            EXPECT_TRUE(!recFx.sendCrossEnter.has_value());
        }
    }

    // 45. P0-A: ApplyPeerModifierMap 同构零互换 (Win<->Win, Mac<->Mac) vs 异构/未知 OS 互换 + 状态机外发 swapCmdCtrl
    void TestApplyPeerModifierMapHomogeneousAndHeterogeneous()
    {
        using namespace SoftKvm::HidUsage;

        // Win <-> Win 同构：Alt+Tab / Win+Tab 全部原样直通，绝不互换
        EXPECT_TRUE(!SoftKvm::ShouldSwapPeerModifiers("windows", "windows"));
        EXPECT_TRUE(!SoftKvm::ShouldSwapPeerModifiers("Windows", "win32"));
        EXPECT_EQ(SoftKvm::ApplyPeerModifierMap(kLeftAlt, "windows", "windows"), kLeftAlt);
        EXPECT_EQ(SoftKvm::ApplyPeerModifierMap(kRightAlt, "windows", "windows"), kRightAlt);
        EXPECT_EQ(SoftKvm::ApplyPeerModifierMap(kLeftGui, "windows", "windows"), kLeftGui);
        EXPECT_EQ(SoftKvm::ApplyPeerModifierMap(kRightGui, "windows", "windows"), kRightGui);
        EXPECT_EQ(SoftKvm::ApplyPeerModifierMap(kLeftControl, "windows", "windows"), kLeftControl);
        EXPECT_EQ(SoftKvm::ApplyPeerModifierMap(kTab, "windows", "windows"), kTab);

        // Mac <-> Mac 同构：同样原样直通
        EXPECT_TRUE(!SoftKvm::ShouldSwapPeerModifiers("macos", "macos"));
        EXPECT_TRUE(!SoftKvm::ShouldSwapPeerModifiers("mac", "Darwin"));
        EXPECT_EQ(SoftKvm::ApplyPeerModifierMap(kLeftAlt, "macos", "macos"), kLeftAlt);
        EXPECT_EQ(SoftKvm::ApplyPeerModifierMap(kLeftGui, "macos", "macos"), kLeftGui);
        EXPECT_EQ(SoftKvm::ApplyPeerModifierMap(kRightAlt, "macos", "macos"), kRightAlt);
        EXPECT_EQ(SoftKvm::ApplyPeerModifierMap(kRightGui, "macos", "macos"), kRightGui);

        // Mac <-> Win 异构 & peerOs 未知：保持对称互换 (Alt/Option <-> Win/Cmd)
        EXPECT_TRUE(SoftKvm::ShouldSwapPeerModifiers("windows", "macos"));
        EXPECT_TRUE(SoftKvm::ShouldSwapPeerModifiers("macos", "windows"));
        EXPECT_TRUE(SoftKvm::ShouldSwapPeerModifiers("windows", ""));
        EXPECT_TRUE(SoftKvm::ShouldSwapPeerModifiers("windows", "linux"));

        EXPECT_EQ(SoftKvm::ApplyPeerModifierMap(kLeftAlt, "windows", "macos"), kLeftGui);
        EXPECT_EQ(SoftKvm::ApplyPeerModifierMap(kLeftGui, "windows", "macos"), kLeftAlt);
        EXPECT_EQ(SoftKvm::ApplyPeerModifierMap(kRightAlt, "macos", "windows"), kRightGui);
        EXPECT_EQ(SoftKvm::ApplyPeerModifierMap(kRightGui, "macos", "windows"), kRightAlt);
        EXPECT_EQ(SoftKvm::ApplyPeerModifierMap(kLeftAlt, "windows", ""), kLeftGui);
        EXPECT_EQ(SoftKvm::ApplyPeerModifierMap(kLeftGui, "windows", ""), kLeftAlt);
        EXPECT_EQ(SoftKvm::ApplyPeerModifierMap(kLeftControl, "windows", "macos"), kLeftControl);
        EXPECT_EQ(SoftKvm::ApplyPeerModifierMap(kLeftShift, "windows", "macos"), kLeftShift);

        // 状态机外发 KvmCrossEnter::swapCmdCtrl 在 Win<->Win 同构时自动置 false，在 Win<->Mac 时置 true
        PeerProtocol::PeerDisplayDescriptor dispA{};
        dispA.displayKey = "win-a-disp";
        dispA.isActive = true;
        dispA.boundsX = 0.0;
        dispA.boundsY = 0.0;
        dispA.boundsW = 1920.0;
        dispA.boundsH = 1080.0;
        dispA.orientedWidthMm = 527.0;
        dispA.orientedHeightMm = 296.0;

        PeerProtocol::PeerDisplayDescriptor dispB = dispA;
        dispB.displayKey = "peer-disp";

        PeerProtocol::PeerHostTopology localTopo{};
        localTopo.hostId = "win-a";
        localTopo.os = "windows";
        localTopo.activeDisplayCount = 1;
        localTopo.displays = { dispA };

        PeerProtocol::PeerHostTopology peerWinTopo{};
        peerWinTopo.hostId = "win-b";
        peerWinTopo.os = "windows";
        peerWinTopo.activeDisplayCount = 1;
        peerWinTopo.displays = { dispB };

        auto layoutWin = PeerLayout::MakeDefaultLayout("win-a", dispA, "win-b", dispB, 1000);
        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.swapCmdCtrl = true;
        cfg.role = SoftKvm::KvmRole::Controller;
        sm.Configure(cfg, "win-a");
        sm.UpdateContext(true, localTopo, peerWinTopo, layoutWin);
        EXPECT_TRUE(!sm.EffectiveOutboundSwapCmdCtrl());

        sm.ToggleCrossingMode(100);
        auto enterWinFx = sm.OnLocalCursorAt(1919.0, 540.0, 4, 0, 1000, 110);
        EXPECT_TRUE(enterWinFx.sendCrossEnter.has_value());
        EXPECT_TRUE(!enterWinFx.sendCrossEnter->swapCmdCtrl);

        // 切换为 Mac 对端 -> EffectiveOutboundSwapCmdCtrl 自动为 true
        PeerProtocol::PeerHostTopology peerMacTopo = peerWinTopo;
        peerMacTopo.hostId = "mac-b";
        peerMacTopo.os = "macos";
        auto layoutMac = PeerLayout::MakeDefaultLayout("win-a", dispA, "mac-b", dispB, 2000);
        sm.OnAbortOrDisconnect("switch");
        sm.UpdateContext(true, localTopo, peerMacTopo, layoutMac);
        EXPECT_TRUE(sm.EffectiveOutboundSwapCmdCtrl());
        sm.ToggleCrossingMode(200);
        auto enterMacFx = sm.OnLocalCursorAt(1919.0, 540.0, 4, 0, 2000, 210);
        EXPECT_TRUE(enterMacFx.sendCrossEnter.has_value());
        EXPECT_TRUE(enterMacFx.sendCrossEnter->swapCmdCtrl);
    }

    // 46. P0-B: SecureDesktopEscapeDetector 抗抖动触发 & OnControlledDesktopInaccessible 绝不产生 (0,0) 瞬移
    void TestSecureDesktopEscapeDetectorAndSafeReclaim()
    {
        SoftKvm::SecureDesktopEscapeDetector det;

        // 非 ControlledByPeer 绝不触发
        EXPECT_TRUE(!det.Observe(SoftKvm::KvmState::Locked, false, false, 100));
        EXPECT_TRUE(!det.Observe(SoftKvm::KvmState::ArmedLocal, false, false, 150));
        EXPECT_TRUE(!det.Observe(SoftKvm::KvmState::CrossedToPeer, false, false, 200));
        EXPECT_EQ(det.ConsecutiveFailures(), 0u);

        // UIPI 高权普通窗口（GetCursorPos 与 OpenInputDesktop 均成功）绝不误触发
        EXPECT_TRUE(!det.Observe(SoftKvm::KvmState::ControlledByPeer, true, true, 300));
        EXPECT_EQ(det.ConsecutiveFailures(), 0u);

        // 单帧/双帧偶发抖动后恢复 -> 清零不触发
        EXPECT_TRUE(!det.Observe(SoftKvm::KvmState::ControlledByPeer, false, true, 400));
        EXPECT_TRUE(!det.Observe(SoftKvm::KvmState::ControlledByPeer, true, false, 430));
        EXPECT_EQ(det.ConsecutiveFailures(), 2u);
        EXPECT_TRUE(!det.Observe(SoftKvm::KvmState::ControlledByPeer, true, true, 440));
        EXPECT_EQ(det.ConsecutiveFailures(), 0u);

        // 连续 3 帧但跨度 <45ms 不触发；第 4 帧达到 >=45ms 触发一次并重置
        EXPECT_TRUE(!det.Observe(SoftKvm::KvmState::ControlledByPeer, false, false, 500));
        EXPECT_TRUE(!det.Observe(SoftKvm::KvmState::ControlledByPeer, false, false, 515));
        EXPECT_TRUE(!det.Observe(SoftKvm::KvmState::ControlledByPeer, false, false, 535));
        EXPECT_TRUE(det.Observe(SoftKvm::KvmState::ControlledByPeer, false, false, 545));
        EXPECT_EQ(det.ConsecutiveFailures(), 0u);

        // 触发后不会在单帧再次误触发
        EXPECT_TRUE(!det.Observe(SoftKvm::KvmState::ControlledByPeer, false, false, 560));
        EXPECT_EQ(det.ConsecutiveFailures(), 1u);

        // 状态机场景 1：存在有效接缝与跨入锚点 -> 发出精确边缘回退坐标的 0x31 KvmCrossLeave，绝非 (0,0)
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-disp";
        macDisp.isActive = true;
        macDisp.boundsX = 0.0;
        macDisp.boundsY = 0.0;
        macDisp.boundsW = 2560.0;
        macDisp.boundsH = 1440.0;
        macDisp.orientedWidthMm = 597.0;
        macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-disp";
        winDisp.isActive = true;
        winDisp.boundsX = 0.0;
        winDisp.boundsY = 0.0;
        winDisp.boundsW = 1920.0;
        winDisp.boundsH = 1080.0;
        winDisp.orientedWidthMm = 597.0;
        winDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host";
        winTopo.os = "windows";
        winTopo.activeDisplayCount = 1;
        winTopo.displays = { winDisp };

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host";
        macTopo.os = "macos";
        macTopo.activeDisplayCount = 1;
        macTopo.displays = { macDisp };

        auto layout = PeerLayout::MakeDefaultLayout("mac-host", macDisp, "win-host", winDisp, 1000);
        SoftKvm::SoftKvmStateMachine controlledSm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.role = SoftKvm::KvmRole::Controlled;
        controlledSm.Configure(cfg, "win-host");
        controlledSm.UpdateContext(true, winTopo, macTopo, layout);

        SoftKvm::KvmCrossEnterMessage enter{};
        enter.sessionId = 77;
        enter.fromHostId = "mac-host";
        enter.targetDisplayKey = "win-disp";
        enter.entryX = 6.0;
        enter.entryY = 540.0;
        enter.swapCmdCtrl = true;
        enter.tsMs = 1000;
        controlledSm.OnRemoteCrossEnter(enter, 100);
        EXPECT_EQ(controlledSm.State(), SoftKvm::KvmState::PooledLocalFocus);

        auto leaveFx = controlledSm.OnControlledDesktopInaccessible(2000, 200, "secure_desktop_uac");
        EXPECT_EQ(controlledSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(leaveFx.runLocalKeyUpSweep);
        EXPECT_TRUE(leaveFx.sendCrossLeave.has_value());
        EXPECT_TRUE(!leaveFx.sendControlSync.has_value());
        EXPECT_EQ(leaveFx.sendCrossLeave->sessionId, 77u);
        EXPECT_EQ(leaveFx.sendCrossLeave->returnDisplayKey, std::string("mac-disp"));
        EXPECT_EQ(leaveFx.sendCrossLeave->reason, std::string("secure_desktop_uac"));
        // 严禁 (0, 0) 左上角瞬移：应精确落在 Mac 右边缘内缩 6px (2553, ~720)
        EXPECT_TRUE(leaveFx.sendCrossLeave->returnX > 2500.0 && leaveFx.sendCrossLeave->returnX < 2560.0);
        EXPECT_NEAR(leaveFx.sendCrossLeave->returnY, 720.0, 5.0);

        // 状态机场景 2：无有效接缝几何 -> 退回 0x34 emergency_reclaim 原地解锁，绝不发 (0,0) KvmCrossLeave
        SoftKvm::SoftKvmStateMachine noGeomSm;
        noGeomSm.Configure(cfg, "win-host");
        noGeomSm.OnRemoteCrossEnter(enter, 300);
        EXPECT_EQ(noGeomSm.State(), SoftKvm::KvmState::PooledLocalFocus);

        auto reclaimFx = noGeomSm.OnControlledDesktopInaccessible(3000, 350, "secure_desktop_uac");
        EXPECT_EQ(noGeomSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(reclaimFx.runLocalKeyUpSweep);
        EXPECT_TRUE(!reclaimFx.sendCrossLeave.has_value());
        EXPECT_TRUE(reclaimFx.sendControlSync.has_value());
        EXPECT_EQ(reclaimFx.sendControlSync->sessionId, 77u);
        EXPECT_EQ(reclaimFx.sendControlSync->action, std::string("emergency_reclaim"));
        EXPECT_EQ(reclaimFx.sendControlSync->targetDisplayKey, std::string(""));
        // M6 回归：绝不将 reason 错填到 role_sync 专用的 controllerHostId 字段
        EXPECT_EQ(reclaimFx.sendControlSync->controllerHostId, std::string(""));
        EXPECT_EQ(reclaimFx.sendControlSync->roleUpdatedAtMs, 0);
        auto reclaimJson = SoftKvm::SerializeKvmControlSync(*reclaimFx.sendControlSync);
        EXPECT_TRUE(reclaimJson.find("controllerHostId") == std::string::npos);
        EXPECT_TRUE(reclaimJson.find("secure_desktop_uac") == std::string::npos);
        auto parsedReclaim = SoftKvm::ParseKvmControlSync(reclaimJson);
        EXPECT_TRUE(parsedReclaim.has_value());
        EXPECT_EQ(parsedReclaim->sessionId, 77u);
        EXPECT_EQ(parsedReclaim->action, std::string("emergency_reclaim"));
        EXPECT_EQ(parsedReclaim->controllerHostId, std::string(""));
    }

    // 47. P0-C: BuildElevatedTaskXmlUtf8 电池供电标志 & 特殊路径 XML 实体转义
    void TestBuildElevatedTaskXmlUtf8BatteriesAndEscaping()
    {
        auto basicXml = SoftKvm::BuildElevatedTaskXmlUtf8("C:\\Program Files\\MiDisplay\\MiDisplay.exe");
        EXPECT_TRUE(basicXml.has_value());
        EXPECT_TRUE(basicXml->find("encoding=\"UTF-16\"") != std::string::npos);
        EXPECT_TRUE(basicXml->find("<LogonTrigger>") != std::string::npos);
        EXPECT_TRUE(basicXml->find("<Enabled>true</Enabled>") != std::string::npos);
        EXPECT_TRUE(basicXml->find("<LogonType>InteractiveToken</LogonType>") != std::string::npos);
        EXPECT_TRUE(basicXml->find("<RunLevel>HighestAvailable</RunLevel>") != std::string::npos);
        EXPECT_TRUE(basicXml->find("<MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>") != std::string::npos);
        EXPECT_TRUE(basicXml->find("<DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>") != std::string::npos);
        EXPECT_TRUE(basicXml->find("<StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>") != std::string::npos);
        EXPECT_TRUE(basicXml->find("<ExecutionTimeLimit>PT0S</ExecutionTimeLimit>") != std::string::npos);
        EXPECT_TRUE(basicXml->find("<Command>\"C:\\Program Files\\MiDisplay\\MiDisplay.exe\"</Command>") != std::string::npos);

        // 含 & < > " ' 特殊字符路径的严格 XML 实体转义校验
        auto specialXml = SoftKvm::BuildElevatedTaskXmlUtf8("C:\\R&D's \"Lab\" <1>\\MiDisplay.exe");
        EXPECT_TRUE(specialXml.has_value());
        EXPECT_TRUE(specialXml->find(
            "<Command>\"C:\\R&amp;D&apos;s &quot;Lab&quot; &lt;1&gt;\\MiDisplay.exe\"</Command>") != std::string::npos);

        // 空路径或控制字符（CR/LF/NUL）必须拒绝
        EXPECT_TRUE(!SoftKvm::BuildElevatedTaskXmlUtf8("").has_value());
        EXPECT_TRUE(!SoftKvm::BuildElevatedTaskXmlUtf8("C:\\MiDisplay.exe\n--bad").has_value());
        EXPECT_TRUE(!SoftKvm::BuildElevatedTaskXmlUtf8("C:\\MiDisplay.exe\r--bad").has_value());

        // /XML 参数构造器与 /Run 参数校验
        auto xmlArgs = SoftKvm::BuildCreateElevatedTaskFromXmlArgsUtf8("C:\\Temp\\MiDisplayElevatedTask-1234.xml");
        EXPECT_TRUE(xmlArgs.has_value());
        EXPECT_TRUE(xmlArgs->find("/Create /TN \"MiDisplayElevated\" /XML \"C:\\Temp\\MiDisplayElevatedTask-1234.xml\" /F") != std::string::npos);
        EXPECT_EQ(SoftKvm::BuildRunElevatedTaskArgsUtf8(), std::string("/Run /TN \"MiDisplayElevated\""));
    }

    // 48. Toggle 快捷键校验、匹配、格式化与历史老配置平滑迁移
    void TestToggleHotkeyValidationAndLegacyConfigMigration()
    {
        // 默认 Ctrl + Alt + K (VK_K = 0x4B)
        SoftKvm::SoftKvmConfig defaults{};
        EXPECT_EQ(defaults.toggleModMask, SoftKvm::kTriggerModCtrl | SoftKvm::kTriggerModAlt);
        EXPECT_EQ(defaults.toggleVk, 0x4Bu);
        EXPECT_TRUE(SoftKvm::ValidateToggleHotkey(defaults.toggleModMask, defaults.toggleVk));
        EXPECT_EQ(SoftKvm::FormatToggleHotkeyUtf8(defaults), std::string("Ctrl + Alt + K"));

        // 禁止空 VK 与纯修饰键 VK（即使带有修饰掩码也必须拒绝）
        EXPECT_TRUE(!SoftKvm::ValidateToggleHotkey(SoftKvm::kTriggerModCtrl, 0x00u));
        EXPECT_EQ(SoftKvm::ValidateToggleHotkeyDetailed(0u, 0x00u), SoftKvm::ToggleHotkeyValidationError::EmptyKey);
        uint16_t const modVks[] = { 0x10u, 0x11u, 0x12u, 0x14u, 0x5Bu, 0x5Cu, 0xA0u, 0xA1u, 0xA2u, 0xA3u, 0xA4u, 0xA5u };
        for (uint16_t vk : modVks)
        {
            EXPECT_TRUE(!SoftKvm::ValidateToggleHotkey(0u, vk));
            EXPECT_TRUE(!SoftKvm::ValidateToggleHotkey(SoftKvm::kTriggerModCtrl | SoftKvm::kTriggerModAlt, vk));
            EXPECT_EQ(SoftKvm::ValidateToggleHotkeyDetailed(SoftKvm::kTriggerModCtrl, vk),
                SoftKvm::ToggleHotkeyValidationError::ModifierOnlyKey);
        }

        // 禁止裸 Esc（保护 3xEsc 紧急收回），带修饰键的 Esc 允许
        EXPECT_TRUE(!SoftKvm::ValidateToggleHotkey(0u, 0x1Bu));
        EXPECT_EQ(SoftKvm::ValidateToggleHotkeyDetailed(0u, 0x1Bu),
            SoftKvm::ToggleHotkeyValidationError::BareEscapeForbidden);
        EXPECT_TRUE(SoftKvm::ValidateToggleHotkey(SoftKvm::kTriggerModCtrl | SoftKvm::kTriggerModAlt, 0x1Bu));

        // 禁止无修饰键普通主键；允许 F1..F12 无修饰键或带修饰键
        EXPECT_TRUE(!SoftKvm::ValidateToggleHotkey(0u, 0x4Bu)); // bare 'K'
        EXPECT_EQ(SoftKvm::ValidateToggleHotkeyDetailed(0u, 0x4Bu),
            SoftKvm::ToggleHotkeyValidationError::MissingModifier);
        EXPECT_TRUE(!SoftKvm::ValidateToggleHotkey(0u, 0x20u)); // bare Space
        for (uint16_t fvk = 0x70u; fvk <= 0x7Bu; ++fvk)
        {
            EXPECT_TRUE(SoftKvm::ValidateToggleHotkey(0u, fvk));
            EXPECT_TRUE(SoftKvm::ValidateToggleHotkey(SoftKvm::kTriggerModCtrl, fvk));
        }
        EXPECT_EQ(SoftKvm::FormatToggleHotkeyUtf8(0u, 0x77u), std::string("F8"));
        EXPECT_EQ(SoftKvm::FormatToggleHotkeyUtf8(SoftKvm::kTriggerModCtrl | SoftKvm::kTriggerModShift, 0x58u),
            std::string("Ctrl + Shift + X"));

        // MatchesToggleHotkey 精确比对 4 个标准修饰键并忽略高位无关位
        EXPECT_TRUE(SoftKvm::MatchesToggleHotkey(defaults,
            SoftKvm::kTriggerModCtrl | SoftKvm::kTriggerModAlt | 0xF000u, 0x4Bu));
        EXPECT_TRUE(!SoftKvm::MatchesToggleHotkey(defaults,
            SoftKvm::kTriggerModCtrl | SoftKvm::kTriggerModAlt | SoftKvm::kTriggerModShift, 0x4Bu));
        EXPECT_TRUE(SoftKvm::MatchesToggleHotkey(0u, 0x77u, 0u, 0x77u));
        EXPECT_TRUE(!SoftKvm::MatchesToggleHotkey(0u, 0x77u, SoftKvm::kTriggerModCtrl, 0x77u));

        // 老配置自动迁移为默认 Ctrl + Alt + K
        auto legacyPreset = SoftKvm::ParseSoftKvmConfigJson(
            "{\"enabled\":true,\"triggerPreset\":0,\"customModMask\":3,\"customVk\":0,\"swapCmdCtrl\":true}");
        EXPECT_TRUE(legacyPreset.has_value());
        EXPECT_EQ(legacyPreset->toggleModMask, SoftKvm::kDefaultToggleModMask);
        EXPECT_EQ(legacyPreset->toggleVk, SoftKvm::kDefaultToggleVk);

        auto legacyNoToggle = SoftKvm::ParseSoftKvmConfigJson("{\"enabled\":false,\"triggerPreset\":2}");
        EXPECT_TRUE(legacyNoToggle.has_value());
        EXPECT_TRUE(!legacyNoToggle->enabled);
        EXPECT_EQ(legacyNoToggle->toggleModMask, SoftKvm::kDefaultToggleModMask);
        EXPECT_EQ(legacyNoToggle->toggleVk, SoftKvm::kDefaultToggleVk);

        auto invalidEscJson = SoftKvm::ParseSoftKvmConfigJson("{\"toggleModMask\":0,\"toggleVk\":27}");
        EXPECT_TRUE(invalidEscJson.has_value());
        EXPECT_EQ(invalidEscJson->toggleModMask, SoftKvm::kDefaultToggleModMask);
        EXPECT_EQ(invalidEscJson->toggleVk, SoftKvm::kDefaultToggleVk);

        auto invalidModOnlyJson = SoftKvm::ParseSoftKvmConfigJson("{\"toggleModMask\":3,\"toggleVk\":17}");
        EXPECT_TRUE(invalidModOnlyJson.has_value());
        EXPECT_EQ(invalidModOnlyJson->toggleModMask, SoftKvm::kDefaultToggleModMask);
        EXPECT_EQ(invalidModOnlyJson->toggleVk, SoftKvm::kDefaultToggleVk);

        // 自定义合法 Toggle 配置往返完整保留
        SoftKvm::SoftKvmConfig customF8{};
        customF8.toggleModMask = 0u;
        customF8.toggleVk = 0x77u; // F8
        auto f8Back = SoftKvm::ParseSoftKvmConfigJson(SoftKvm::SerializeSoftKvmConfigJson(customF8));
        EXPECT_TRUE(f8Back.has_value() && *f8Back == customF8);

        SoftKvm::SoftKvmConfig customCombo{};
        customCombo.toggleModMask = SoftKvm::kTriggerModCtrl | SoftKvm::kTriggerModShift;
        customCombo.toggleVk = 0x58u; // X
        auto comboBack = SoftKvm::ParseSoftKvmConfigJson(SoftKvm::SerializeSoftKvmConfigJson(customCombo));
        EXPECT_TRUE(comboBack.has_value() && *comboBack == customCombo);
    }

    // 49. P0-E2: 第三方慢钩子阻塞 (>=300ms) 恢复队列折叠策略：保留按键/点击/定位，丢弃陈旧位移并衰减尾部最新位移
    void TestSlowHookRecoveryQueueCollapseStrategy()
    {
        SoftKvm::RemoteInjectQueue q;
        uint64_t const t0 = 1000000ULL; // 1.0s

        // 模拟 1010ms 阻塞期间入队的混合序列：
        // 陈旧大位移 -> 按键按下 -> 陈旧大位移 -> 鼠标点击 -> 按键抬起 -> 绝对定位 -> 尾部新鲜大位移
        SoftKvm::PendingInjectOp m1{ SoftKvm::PendingInjectKind::MouseMoveRelative, false, false, 0, 5, 420, -280, t0 + 100000ULL };
        SoftKvm::PendingInjectOp kDown{ SoftKvm::PendingInjectKind::KeyHid, true, false, 0x0004, 5, 0, 0, t0 + 200000ULL };
        SoftKvm::PendingInjectOp m2{ SoftKvm::PendingInjectKind::MouseMoveRelative, false, false, 0, 5, -350, 190, t0 + 500000ULL };
        SoftKvm::PendingInjectOp btnDown{ SoftKvm::PendingInjectKind::MouseButton, true, false, static_cast<uint16_t>(SoftKvm::MouseButtonCode::Left), 5, 0, 0, t0 + 600000ULL };
        SoftKvm::PendingInjectOp kUp{ SoftKvm::PendingInjectKind::KeyHid, false, false, 0x0004, 5, 0, 0, t0 + 700000ULL };
        SoftKvm::PendingInjectOp warp{ SoftKvm::PendingInjectKind::WarpAbsolute, false, false, 0, 5, 800, 600, t0 + 950000ULL };
        SoftKvm::PendingInjectOp mFresh{ SoftKvm::PendingInjectKind::MouseMoveRelative, false, false, 0, 5, 160, -80, t0 + 995000ULL };

        q.Enqueue(m1);
        q.Enqueue(kDown);
        q.Enqueue(m2);
        q.Enqueue(btnDown);
        q.Enqueue(kUp);
        q.Enqueue(warp);
        q.Enqueue(mFresh);

        uint64_t const stallEndUs = t0 + 1010000ULL; // 尾部 mFresh 距结束仅 15ms (<=50ms 窗口)
        auto summary = q.CollapseStaleRelativeMovesAfterStall(stallEndUs);
        EXPECT_EQ(summary.droppedMoveOps, 2u);
        EXPECT_EQ(summary.attenuatedMoveOps, 1u);
        EXPECT_EQ(summary.preservedNonMoveOps, 4u);

        auto ops = q.DrainAll();
        EXPECT_EQ(ops.size(), 5u);
        EXPECT_EQ(ops[0].kind, SoftKvm::PendingInjectKind::KeyHid);
        EXPECT_TRUE(ops[0].down && ops[0].code == 0x0004);
        EXPECT_EQ(ops[1].kind, SoftKvm::PendingInjectKind::MouseButton);
        EXPECT_TRUE(ops[1].down);
        EXPECT_EQ(ops[2].kind, SoftKvm::PendingInjectKind::KeyHid);
        EXPECT_TRUE(!ops[2].down && ops[2].code == 0x0004);
        EXPECT_EQ(ops[3].kind, SoftKvm::PendingInjectKind::WarpAbsolute);
        EXPECT_EQ(ops[3].x, 800);
        EXPECT_EQ(ops[3].y, 600);
        // 尾部新鲜位移 (160, -80) 按比例衰减至最大 48px -> (48, -24)，防止光标飞屏
        EXPECT_EQ(ops[4].kind, SoftKvm::PendingInjectKind::MouseMoveRelative);
        EXPECT_EQ(ops[4].x, 48);
        EXPECT_EQ(ops[4].y, -24);

        // 场景 2：所有位移都陈旧（尾部也在 >50ms 前）-> 全部相对位移丢弃，仅保留按键抬起
        SoftKvm::RemoteInjectQueue q2;
        q2.Enqueue(SoftKvm::PendingInjectOp{ SoftKvm::PendingInjectKind::MouseMoveRelative, false, false, 0, 9, 500, 500, t0 + 100000ULL });
        q2.Enqueue(SoftKvm::PendingInjectOp{ SoftKvm::PendingInjectKind::KeyHid, false, false, SoftKvm::HidUsage::kLeftAlt, 0, 0, 0, t0 + 200000ULL });
        q2.Enqueue(SoftKvm::PendingInjectOp{ SoftKvm::PendingInjectKind::MouseMoveRelative, false, false, 0, 9, 300, -300, t0 + 300000ULL });
        auto sum2 = q2.CollapseStaleRelativeMovesAfterStall(t0 + 1010000ULL);
        EXPECT_EQ(sum2.droppedMoveOps, 2u);
        EXPECT_EQ(sum2.attenuatedMoveOps, 0u);
        EXPECT_EQ(sum2.preservedNonMoveOps, 1u);
        auto ops2 = q2.DrainAll();
        EXPECT_EQ(ops2.size(), 1u);
        EXPECT_EQ(ops2[0].kind, SoftKvm::PendingInjectKind::KeyHid);
        EXPECT_EQ(ops2[0].code, SoftKvm::HidUsage::kLeftAlt);
        EXPECT_TRUE(!ops2[0].down);
    }

    // 50. 纯 Toggle 状态机完整 7 条转移（含被控端光标锁定、再次 Toggle 解锁推回、3xEsc 收回、断线复位）与 0x34 协议对称/乱序过滤
    void TestToggleStateMachineSevenTransitionsAndControlSyncCodec()
    {
        // (1) 0x34 crossing_mode_sync / crossing_mode_reject / polling_rate_sync 字节级 JSON 键名与向后兼容
        auto syncMsg = SoftKvm::MakeCrossingModeSyncMessage(42, false, true, 1765757009123LL, "toggle_lock_on_peer");
        syncMsg.pollingHz = 500;
        std::string syncJson = SoftKvm::SerializeKvmControlSync(syncMsg);
        EXPECT_TRUE(syncJson.find("\"action\":\"crossing_mode_sync\"") != std::string::npos);
        EXPECT_TRUE(syncJson.find("\"crossingActive\":false") != std::string::npos);
        EXPECT_TRUE(syncJson.find("\"cursorLockedOnPeer\":true") != std::string::npos);
        EXPECT_TRUE(syncJson.find("\"reason\":\"toggle_lock_on_peer\"") != std::string::npos);
        EXPECT_TRUE(syncJson.find("\"epochMs\":1765757009123") != std::string::npos);
        EXPECT_TRUE(syncJson.find("\"pollingHz\":500") != std::string::npos);
        auto parsedSync = SoftKvm::ParseKvmControlSync(syncJson);
        EXPECT_TRUE(parsedSync.has_value() && *parsedSync == syncMsg);

        auto pollSyncMsg = SoftKvm::MakePollingRateSyncMessage(0, 1000, 1765757009400LL);
        std::string pollSyncJson = SoftKvm::SerializeKvmControlSync(pollSyncMsg);
        EXPECT_TRUE(pollSyncJson.find("\"action\":\"polling_rate_sync\"") != std::string::npos);
        EXPECT_TRUE(pollSyncJson.find("\"pollingHz\":1000") != std::string::npos);
        auto parsedPollSync = SoftKvm::ParseKvmControlSync(pollSyncJson);
        EXPECT_TRUE(parsedPollSync.has_value() && *parsedPollSync == pollSyncMsg);
        EXPECT_EQ(SoftKvm::PollingRateTierNominalHz(SoftKvm::PollingRateTier::Direct1000Hz), 1000);
        EXPECT_EQ(SoftKvm::PollingRateTierNominalHz(SoftKvm::PollingRateTier::Wifi500Hz), 500);
        EXPECT_EQ(SoftKvm::PollingRateTierNominalHz(SoftKvm::PollingRateTier::Wifi250Hz), 250);

        auto rejectMsg = SoftKvm::MakeCrossingModeRejectMessage(0, "peer_disabled", 1765757009500LL);
        auto parsedReject = SoftKvm::ParseKvmControlSync(SoftKvm::SerializeKvmControlSync(rejectMsg));
        EXPECT_TRUE(parsedReject.has_value() && *parsedReject == rejectMsg);

        // 向后兼容：旧对端 JSON 缺失新字段时安全给默认值
        auto legacySync = SoftKvm::ParseKvmControlSync("{\"sessionId\":5,\"action\":\"emergency_reclaim\",\"targetDisplayKey\":\"\"}");
        EXPECT_TRUE(legacySync.has_value());
        EXPECT_TRUE(!legacySync->crossingActive.has_value());
        EXPECT_TRUE(!legacySync->cursorLockedOnPeer.has_value());
        EXPECT_TRUE(legacySync->reason.empty());
        EXPECT_EQ(legacySync->epochMs, 0);
        EXPECT_EQ(legacySync->pollingHz, 0);

        // (2) 前置校验全部 4 种拒绝枚举
        DualHostTestFixture f;
        {
            SoftKvm::SoftKvmStateMachine checkSm;
            SoftKvm::SoftKvmConfig cfg{};
            cfg.enabled = true;
            cfg.role = SoftKvm::KvmRole::Controller;
            checkSm.Configure(cfg, "win-host");
            checkSm.UpdateContext(false, f.winTopo, f.macTopo, f.layout);
            auto r1 = checkSm.ToggleCrossingMode(100);
            EXPECT_EQ(checkSm.State(), SoftKvm::KvmState::Locked);
            EXPECT_EQ(r1.toggleRejectReason, SoftKvm::ToggleRejectReason::PeerDisconnected);

            checkSm.UpdateContext(true, f.winTopo, f.macTopo, f.layout);
            auto r2 = checkSm.ToggleCrossingMode(110, /*peerSoftKvmEnabled=*/false);
            EXPECT_EQ(checkSm.State(), SoftKvm::KvmState::Locked);
            EXPECT_EQ(r2.toggleRejectReason, SoftKvm::ToggleRejectReason::PeerDisabled);

            PeerProtocol::PeerHostTopology darkPeer = f.macTopo;
            darkPeer.activeDisplayCount = 0;
            darkPeer.displays[0].isActive = false;
            checkSm.UpdateContext(true, f.winTopo, darkPeer, f.layout);
            auto r3 = checkSm.ToggleCrossingMode(120, /*peerSoftKvmEnabled=*/true);
            EXPECT_EQ(checkSm.State(), SoftKvm::KvmState::Locked);
            EXPECT_EQ(r3.toggleRejectReason, SoftKvm::ToggleRejectReason::NoActivePeerDisplay);

            // 有活跃对端屏但无重叠边（相距 2000mm）
            PeerProtocol::SharedPeerLayout farLayout = f.layout;
            farLayout.adjacency.offsetMm = 2000.0;
            checkSm.UpdateContext(true, f.winTopo, f.macTopo, farLayout);
            auto r4 = checkSm.ToggleCrossingMode(130, true);
            EXPECT_EQ(checkSm.State(), SoftKvm::KvmState::Locked);
            EXPECT_EQ(r4.toggleRejectReason, SoftKvm::ToggleRejectReason::NoOverlappingSeam);
        }

        // (3) 端到端 7 条状态转移联调：Win (Controller) <-> Mac (Controlled)
        // 转移 1: Locked + Toggle -> ArmedLocal + 0x34 crossing_mode_sync(true)
        auto t1 = f.winSm.ToggleCrossingMode(1000);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(f.winSm.IsCrossingToggleActive());
        EXPECT_TRUE(t1.sendControlSync.has_value());
        EXPECT_TRUE(t1.crossingActiveChanged.value_or(false));
        EXPECT_TRUE(t1.notifyCrossing.has_value() && t1.notifyCrossing->kind == SoftKvm::CrossingNotificationKind::Activated);

        auto peerT1 = f.macSm.OnRemoteControlSync(*t1.sendControlSync, 1000);
        EXPECT_TRUE(f.macSm.IsRemoteCrossingActive());
        EXPECT_EQ(f.macSm.LastCrossingSyncEpochMs(), 1000);
        EXPECT_TRUE(peerT1.crossingActiveChanged.value_or(false));
        EXPECT_TRUE(peerT1.notifyCrossing.has_value() && peerT1.notifyCrossing->kind == SoftKvm::CrossingNotificationKind::Activated);

        // 转移 3: ArmedLocal + Toggle -> Locked + 0x34 crossing_mode_sync(false)
        auto t3 = f.winSm.ToggleCrossingMode(1100);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(!f.winSm.IsCrossingToggleActive());
        EXPECT_TRUE(t3.sendControlSync.has_value());
        EXPECT_TRUE(!t3.sendControlSync->crossingActive.value_or(true));
        auto peerT3 = f.macSm.OnRemoteControlSync(*t3.sendControlSync, 1100);
        EXPECT_TRUE(!f.macSm.IsRemoteCrossingActive());
        EXPECT_TRUE(peerT3.crossingActiveChanged.has_value() && !(*peerT3.crossingActiveChanged));

        // 防乱序旧包：epochMs = 1050 < 1100 必须丢弃，不得误激活被控端
        auto staleSync = SoftKvm::MakeCrossingModeSyncMessage(0, true, false, 1050, "stale");
        auto stalePeerFx = f.macSm.OnRemoteControlSync(staleSync, 1110);
        EXPECT_TRUE(!f.macSm.IsRemoteCrossingActive());
        EXPECT_TRUE(!stalePeerFx.crossingActiveChanged.has_value());

        // 重新打开并跨入对端（转移 1 -> 转移 2）
        auto t1b = f.winSm.ToggleCrossingMode(1200);
        f.macSm.OnRemoteControlSync(*t1b.sendControlSync, 1200);
        EXPECT_EQ(f.macSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        auto t2 = f.winSm.OnLocalCursorAt(1919.0, 540.0, 12, 0, 1210, 1210);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_TRUE(f.winSm.IsCrossingToggleActive());
        EXPECT_TRUE(f.winSm.CrossingArmedOnRemote());
        EXPECT_TRUE(!f.winSm.IsCursorLockedOnScreen());
        EXPECT_TRUE(!t2.notifyCrossing.has_value());
        f.macSm.OnRemoteCrossEnter(*t2.sendCrossEnter, 1210);
        EXPECT_EQ(f.macSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(f.macSm.IsRemoteCrossingActive());
        EXPECT_TRUE(f.macSm.CrossingArmedOnRemote());

        // 转移 5: 触发对称 Cursor Lock -> 保持各自焦点状态不变，光标锁定在当前屏并冻结接缝与辉光！
        auto t5 = f.winSm.ToggleCursorLock(1300);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_TRUE(f.winSm.IsCrossingToggleActive());
        EXPECT_TRUE(!f.winSm.CrossingArmedOnRemote());
        EXPECT_TRUE(f.winSm.IsCursorLockedOnScreen());
        EXPECT_TRUE(!t5.setLocalCursorLocked.has_value());
        EXPECT_TRUE(t5.sendControlSync.has_value());
        EXPECT_TRUE(t5.sendControlSync->crossingActive.value_or(false));
        EXPECT_TRUE(t5.sendControlSync->cursorLockedOnPeer.value_or(false));
        EXPECT_TRUE(t5.notifyCrossing.has_value()
            && t5.notifyCrossing->kind == SoftKvm::CrossingNotificationKind::CursorLocked);

        auto peerT5 = f.macSm.OnRemoteControlSync(*t5.sendControlSync, 1300);
        EXPECT_EQ(f.macSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(f.macSm.IsCursorLockedOnScreen());
        EXPECT_TRUE(!f.macSm.IsRemoteCrossingActive());
        EXPECT_TRUE(!f.macSm.CrossingArmedOnRemote());
        EXPECT_TRUE(peerT5.notifyCrossing.has_value()
            && peerT5.notifyCrossing->kind == SoftKvm::CrossingNotificationKind::CursorLocked);

        // 在途旧 0x32 带 kBatchFlagCrossingArmedOnRemote 绝不可覆写权威 0x34 锁定态
        {
            SoftKvm::KvmInputBatch oldBatch{};
            oldBatch.sessionId = t2.sendCrossEnter->sessionId;
            oldBatch.batchFlags = SoftKvm::kBatchFlagCrossingArmedOnRemote;
            f.macSm.OnRemoteInputBatch(oldBatch, 1310);
        }
        EXPECT_TRUE(!f.macSm.IsRemoteCrossingActive());
        EXPECT_TRUE(!f.macSm.CrossingArmedOnRemote());

        // 锁定态推左边缘绝不触发跨屏
        f.macSm.OnLocalCursorAt(40.0, 720.0, 34, 0, 1350, 1350);
        auto lockedPush = f.macSm.OnLocalCursorAt(0.0, 720.0, -40, 0, 1360, 1360);
        EXPECT_EQ(f.macSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(!lockedPush.sendCrossEnter.has_value());

        // 转移 6: 再次触发 ToggleCursorLock -> 重新解锁共享边！
        auto t6 = f.winSm.ToggleCursorLock(1400);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_TRUE(f.winSm.IsCrossingToggleActive());
        EXPECT_TRUE(f.winSm.CrossingArmedOnRemote());
        EXPECT_TRUE(!f.winSm.IsCursorLockedOnScreen());
        EXPECT_TRUE(t6.sendControlSync.has_value());
        EXPECT_TRUE(t6.sendControlSync->crossingActive.value_or(false));
        EXPECT_TRUE(!t6.sendControlSync->cursorLockedOnPeer.value_or(true));

        auto peerT6 = f.macSm.OnRemoteControlSync(*t6.sendControlSync, 1400);
        EXPECT_TRUE(f.macSm.IsRemoteCrossingActive());
        EXPECT_TRUE(f.macSm.CrossingArmedOnRemote());
        EXPECT_TRUE(peerT6.notifyCrossing.has_value()
            && peerT6.notifyCrossing->kind == SoftKvm::CrossingNotificationKind::CursorUnlocked);

        // 转移 4: 解锁后推左边缘对称 0x30 跨回 Win -> Mac 进入 PooledRemoteFocus，Win 进入 PooledLocalFocus
        auto retCross = f.macSm.OnLocalCursorAt(0.0, 720.0, -40, 0, 1450, 1450);
        EXPECT_EQ(f.macSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_TRUE(retCross.sendCrossEnter.has_value());
        auto ctrlReturn = f.winSm.OnRemoteCrossEnter(*retCross.sendCrossEnter, 1450);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(f.winSm.IsCrossingToggleActive());
        EXPECT_TRUE(!ctrlReturn.notifyCrossing.has_value());

        // 转移 7: 锁定态下触发 3xEsc 强制退出 -> 双端归 Locked 且全状态复位
        f.winSm.OnLocalCursorAt(1880.0, 540.0, -33, 0, 1500, 1500);
        auto reCross = f.winSm.OnLocalCursorAt(1919.0, 540.0, 39, 0, 1520, 1520);
        f.macSm.OnRemoteCrossEnter(*reCross.sendCrossEnter, 1520);
        auto lockAgain = f.winSm.ToggleCursorLock(1550);
        f.macSm.OnRemoteControlSync(*lockAgain.sendControlSync, 1550);
        EXPECT_TRUE(f.winSm.IsCursorLockedOnScreen());

        auto t7 = f.winSm.OnEmergencyReclaim(1600);
        EXPECT_EQ(f.winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(!f.winSm.IsCrossingToggleActive());
        EXPECT_TRUE(!f.winSm.IsCursorLockedOnScreen());
        EXPECT_TRUE(t7.setLocalCursorLocked.has_value() && !(*t7.setLocalCursorLocked));
        EXPECT_TRUE(t7.sendKeyUpSweep.has_value());
        EXPECT_TRUE(t7.sendControlSync.has_value() && t7.sendControlSync->action == "emergency_reclaim");
        EXPECT_TRUE(t7.sendCrossingModeSync.has_value() && t7.sendCrossingModeSync->action == "crossing_mode_sync");
        EXPECT_TRUE(!t7.sendCrossingModeSync->crossingActive.value_or(true));
        EXPECT_TRUE(t7.notifyCrossing.has_value()
            && t7.notifyCrossing->kind == SoftKvm::CrossingNotificationKind::DeactivatedReclaimedToController);

        auto peerT7 = f.macSm.OnRemoteControlSync(*t7.sendControlSync, 1600);
        EXPECT_EQ(f.macSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(!f.macSm.IsRemoteCrossingActive());
        EXPECT_TRUE(peerT7.runLocalKeyUpSweep);

        // 断线与 Reset 彻底清空 epochMs 与全部跨屏状态
        auto discToggle = f.winSm.ToggleCrossingMode(1700);
        f.macSm.OnRemoteControlSync(*discToggle.sendControlSync, 1700);
        EXPECT_EQ(f.macSm.LastCrossingSyncEpochMs(), 1700);
        f.winSm.OnAbortOrDisconnect("disconnect");
        f.macSm.OnAbortOrDisconnect("disconnect");
        EXPECT_TRUE(!f.winSm.IsCrossingToggleActive());
        EXPECT_TRUE(!f.macSm.IsRemoteCrossingActive());
        EXPECT_EQ(f.macSm.LastCrossingSyncEpochMs(), 0);
        // 断线重连后较小 epochMs = 100 必须可再次正常接受
        auto reconnectSync = SoftKvm::MakeCrossingModeSyncMessage(0, true, false, 100, "toggle_on");
        f.macSm.OnRemoteControlSync(reconnectSync, 100);
        EXPECT_TRUE(f.macSm.IsRemoteCrossingActive());
        f.macSm.Reset();
        EXPECT_TRUE(!f.macSm.IsRemoteCrossingActive());
        EXPECT_EQ(f.macSm.LastCrossingSyncEpochMs(), 0);
    }

    // 51. 12 DIP 边角防误触死区 + 纯函数窄带近边辉光判定曲线、4 DIP 滞回与多接缝最近选择
    void TestCornerDeadzoneAndNarrowBandEdgeGlow()
    {
        DualHostTestFixture f;
        auto const& geom = f.winSm.Geometry();
        EXPECT_TRUE(geom.valid);
        EXPECT_NEAR(geom.LocalSeamStart(), 0.0, 0.5);
        EXPECT_NEAR(geom.LocalSeamEnd(), 1080.0, 0.5);

        // (1) 长度 >= 60 DIP 时两端各留 12 DIP 死区（非校准模式）
        EXPECT_TRUE(!SoftKvm::CheckSeamCrossing(geom, std::nullopt, 1919.0, 0.0, 6, 0, false, false).has_value());
        EXPECT_TRUE(!SoftKvm::CheckSeamCrossing(geom, std::nullopt, 1919.0, 11.9, 6, 0, false, false).has_value());
        EXPECT_TRUE(SoftKvm::CheckSeamCrossing(geom, std::nullopt, 1919.0, 12.0, 6, 0, false, false).has_value());
        EXPECT_TRUE(SoftKvm::CheckSeamCrossing(geom, std::nullopt, 1919.0, 540.0, 6, 0, false, false).has_value());
        EXPECT_TRUE(SoftKvm::CheckSeamCrossing(geom, std::nullopt, 1919.0, 1068.0, 6, 0, false, false).has_value());
        EXPECT_TRUE(!SoftKvm::CheckSeamCrossing(geom, std::nullopt, 1919.0, 1068.1, 6, 0, false, false).has_value());
        EXPECT_TRUE(!SoftKvm::CheckSeamCrossing(geom, std::nullopt, 1919.0, 1079.0, 6, 0, false, false).has_value());

        // 校准模式绕过边角死区
        EXPECT_TRUE(SoftKvm::CheckSeamCrossing(geom, std::nullopt, 1919.0, 5.0, 6, 0, false, true).has_value());
        EXPECT_TRUE(SoftKvm::CheckSeamCrossing(geom, std::nullopt, 1919.0, 1075.0, 6, 0, false, true).has_value());

        // 短边缝（< 60 DIP）不应用死区
        SoftKvm::ResolvedCrossingGeometry shortGeom = geom;
        shortGeom.seam.anchorStartLogical = 500.0;
        shortGeom.seam.anchorEndLogical = 550.0;
        EXPECT_TRUE(SoftKvm::CheckSeamCrossing(shortGeom, std::nullopt, 1919.0, 502.0, 6, 0, false, false).has_value());

        // (2) 窄带近边辉光判定器（isGlowAllowed == false 恒隐）
        auto offGlow = SoftKvm::EvaluateEdgeGlow(1919.0, 540.0, f.winSm.Geometries(), false, "");
        EXPECT_TRUE(!offGlow.visible);
        EXPECT_NEAR(offGlow.alpha, 0.0f, 1e-6f);

        // smoothstep 曲线校验：dist = 0/4 -> 1.0, dist = 16 -> 0.5, dist = 10 -> 0.84375, dist = 22 -> 0.15625, dist = 28 -> 0.0
        auto g0 = SoftKvm::EvaluateEdgeGlow(1919.0, 540.0, f.winSm.Geometries(), true, "");
        EXPECT_TRUE(g0.visible);
        EXPECT_NEAR(g0.alpha, 1.0f, 1e-5f);
        auto g4 = SoftKvm::EvaluateEdgeGlow(1915.0, 540.0, f.winSm.Geometries(), true, "");
        EXPECT_TRUE(g4.visible);
        EXPECT_NEAR(g4.alpha, 1.0f, 1e-5f);
        auto g10 = SoftKvm::EvaluateEdgeGlow(1909.0, 540.0, f.winSm.Geometries(), true, "");
        EXPECT_TRUE(g10.visible);
        EXPECT_NEAR(g10.alpha, 0.84375f, 1e-5f);
        auto g16 = SoftKvm::EvaluateEdgeGlow(1903.0, 540.0, f.winSm.Geometries(), true, "");
        EXPECT_TRUE(g16.visible);
        EXPECT_NEAR(g16.alpha, 0.5f, 1e-5f);
        auto g22 = SoftKvm::EvaluateEdgeGlow(1897.0, 540.0, f.winSm.Geometries(), true, "");
        EXPECT_TRUE(g22.visible);
        EXPECT_NEAR(g22.alpha, 0.15625f, 1e-5f);
        auto g28 = SoftKvm::EvaluateEdgeGlow(1891.0, 540.0, f.winSm.Geometries(), true, "");
        EXPECT_TRUE(g28.visible);
        EXPECT_NEAR(g28.alpha, 0.0f, 1e-5f);

        // 4 DIP 滞回：未激活时 28.5 不可进入；已激活同接缝时 30.0 保持可见、32.1 隐藏；不同接缝 ID 不享受滞回
        auto gEnterMiss = SoftKvm::EvaluateEdgeGlow(1890.5, 540.0, f.winSm.Geometries(), true, "");
        EXPECT_TRUE(!gEnterMiss.visible);
        auto gHystKeep = SoftKvm::EvaluateEdgeGlow(1889.0, 540.0, f.winSm.Geometries(), true, g16.seamId);
        EXPECT_TRUE(gHystKeep.visible);
        EXPECT_EQ(gHystKeep.seamId, g16.seamId);
        auto gHystExit = SoftKvm::EvaluateEdgeGlow(1886.9, 540.0, f.winSm.Geometries(), true, g16.seamId);
        EXPECT_TRUE(!gHystExit.visible);
        auto gWrongSeamHyst = SoftKvm::EvaluateEdgeGlow(1889.0, 540.0, f.winSm.Geometries(), true, "other-seam");
        EXPECT_TRUE(!gWrongSeamHyst.visible);

        // 平行段限制 [min - 8.0, max + 8.0]
        SoftKvm::ResolvedCrossingGeometry partialGeom = geom;
        partialGeom.seam.anchorStartLogical = 200.0;
        partialGeom.seam.anchorEndLogical = 600.0;
        std::vector<SoftKvm::ResolvedCrossingGeometry> partialVec{ partialGeom };
        EXPECT_TRUE(SoftKvm::EvaluateEdgeGlow(1915.0, 192.0, partialVec, true, "").visible);
        EXPECT_TRUE(!SoftKvm::EvaluateEdgeGlow(1915.0, 191.9, partialVec, true, "").visible);
        EXPECT_TRUE(SoftKvm::EvaluateEdgeGlow(1915.0, 608.0, partialVec, true, "").visible);
        EXPECT_TRUE(!SoftKvm::EvaluateEdgeGlow(1915.0, 608.1, partialVec, true, "").visible);

        // 多接缝仅返回垂直距离最近的一条
        SoftKvm::ResolvedCrossingGeometry topGeom = geom;
        topGeom.localExitEdge = PeerLayout::AdjacencyEdge::Top;
        topGeom.edgeOnAnchor = PeerLayout::AdjacencyEdge::Top;
        topGeom.peerDisplay.displayKey = "mac-top";
        topGeom.seam.anchorStartLogical = 0.0;
        topGeom.seam.anchorEndLogical = 1920.0;
        std::vector<SoftKvm::ResolvedCrossingGeometry> multiSeams{ geom, topGeom };
        // 右上角 (1905, 6)：距 Right 边 14 DIP，距 Top 边 6 DIP -> 选中 Top 边
        auto nearestTop = SoftKvm::EvaluateEdgeGlow(1905.0, 6.0, multiSeams, true, "");
        EXPECT_TRUE(nearestTop.visible);
        EXPECT_EQ(nearestTop.seam.edge, PeerLayout::AdjacencyEdge::Top);
        // 右上角 (1914, 15)：距 Right 边 5 DIP，距 Top 边 15 DIP -> 选中 Right 边
        auto nearestRight = SoftKvm::EvaluateEdgeGlow(1914.0, 15.0, multiSeams, true, "");
        EXPECT_TRUE(nearestRight.visible);
        EXPECT_EQ(nearestRight.seam.edge, PeerLayout::AdjacencyEdge::Right);

        // 状态机便捷方法在被控端锁定时恒隐
        auto onFx = f.winSm.ToggleCrossingMode(2000);
        f.macSm.OnRemoteControlSync(*onFx.sendControlSync, 2000);
        EXPECT_TRUE(f.winSm.EvaluateEdgeGlow(1915.0, 540.0).visible);
        auto crossFx = f.winSm.OnLocalCursorAt(1919.0, 540.0, 10, 0, 2010, 2010);
        EXPECT_TRUE(crossFx.crossedSeam);
        EXPECT_TRUE(!f.winSm.EvaluateEdgeGlow(1915.0, 540.0).visible); // 停止采样，保留最后一帧做淡出
        auto const arrivalFx = f.macSm.OnRemoteCrossEnter(*crossFx.sendCrossEnter, 2010);
        EXPECT_TRUE(arrivalFx.crossedSeam && arrivalFx.warpLocalCursor.has_value());
        EXPECT_TRUE(f.macSm.EvaluateEdgeGlow(6.0, 720.0).visible);       // 落点在预亮区内，由视觉线程防止重亮
        auto lockFx = f.winSm.ToggleCrossingMode(2050);
        f.macSm.OnRemoteControlSync(*lockFx.sendControlSync, 2050);
        EXPECT_TRUE(!f.macSm.EvaluateEdgeGlow(6.0, 720.0).visible);      // 被控端锁定态贴边绝不亮起
    }

    void TestGlowLanding()
    {
        using namespace SoftKvm::Glow;
        DualHostTestFixture f;
        auto at = [&](double inward) {
            return SoftKvm::EvaluateEdgeGlow(1919 - inward, 540, f.winSm.Geometries(), true);
        };
        Landing stop{ at(6).seamId, 6 };
        EXPECT_TRUE(stop.Suppress(at(6)));
        EXPECT_TRUE(stop.Suppress(at(13)));
        EXPECT_TRUE(stop.Suppress(at(12)));
        EXPECT_TRUE(!stop.Suppress(at(11))); // deliberately turned back
        EXPECT_TRUE(!stop.Suppress(at(12)));
        stop = { at(6).seamId, 6 };
        EXPECT_TRUE(!stop.Suppress(at(28)));
        EXPECT_TRUE(!stop.Suppress(at(7)));
        stop = { "other", 6 };
        EXPECT_TRUE(!stop.Suppress(at(7)));
    }

    void TestDualEdgeGlow()
    {
        using namespace SoftKvm::Glow;
        DualHostTestFixture f;
        EXPECT_EQ(CurrentMode(f.winSm, false), Mode::Off);
        auto enabled = f.winSm.ToggleCrossingMode(2000);
        f.macSm.OnRemoteControlSync(*enabled.sendControlSync, 2000);
        EXPECT_EQ(CurrentMode(f.winSm, false), Mode::Local);
        EXPECT_EQ(CurrentMode(f.macSm, false), Mode::Peer);
        EXPECT_EQ(CurrentMode(f.winSm, true), Mode::Off);

        auto const& win = f.winSm.Geometries();
        auto const& mac = f.macSm.Geometries();
        auto glow = f.winSm.EvaluateEdgeGlow(1919, 540);
        auto bytes = Encode(glow, win);
        std::vector<uint8_t> const wire{ 1, 255, 0, 0, 128, 0, 5, 5, 'w','i','n','-','1', 'm','a','c','-','1' };
        EXPECT_EQ(bytes, wire);
        auto preview = Decode(bytes, mac);
        EXPECT_TRUE(preview && preview->visible);
        EXPECT_NEAR(preview->centerLogical, 720, 0.02);
        EXPECT_NEAR(preview->alpha, 0.57, 1e-5);
        EXPECT_TRUE(!Decode(bytes, win));
        EXPECT_TRUE(!Decode(bytes, {}));
        auto badKeys = win;
        badKeys[glow.seamIndex].localDisplay.displayKey[0] = '\0';
        EXPECT_TRUE(Encode(glow, badKeys).empty());
        for (size_t i : { 0, 1, 2, 3, 6, 7, 9, 16 })
        {
            auto invalid = bytes;
            invalid[i] = i == 1 ? 0 : 99;
            EXPECT_TRUE(!Decode(invalid, mac));
        }
        bytes.pop_back();
        EXPECT_TRUE(!Decode(bytes, mac));
        auto hidden = Decode(Encode({}, {}), mac);
        EXPECT_TRUE(hidden && !hidden->visible);

        // Horizontal partial seam, different origins and DPI. Clamp the
        // 8px hysteresis band to the actual overlap on both displays.
        auto top = f.winSm.Geometry(), bottom = f.macSm.Geometry();
        top.localExitEdge = PeerLayout::AdjacencyEdge::Top;
        bottom.localExitEdge = PeerLayout::AdjacencyEdge::Bottom;
        top.localIsAnchor = true;
        bottom.localIsAnchor = false;
        top.seam.anchorStartLogical = 200;
        top.seam.anchorEndLogical = 600;
        bottom.seam.peerStartLogical = -800;
        bottom.seam.peerEndLogical = 0;
        for (double x : { 192., 300., 600., 608. })
        {
            auto source = SoftKvm::EvaluateEdgeGlow(x, 2, { top }, true);
            auto mapped = Decode(Encode(source, { top }), { bottom });
            EXPECT_TRUE(mapped && mapped->visible);
            EXPECT_NEAR(mapped->centerLogical, -800 + 2 * (std::clamp(x, 200., 600.) - 200), 0.02);
        }
        auto cross = f.winSm.OnLocalCursorAt(1919, 540, 10, 0, 2010, 2010);
        f.macSm.OnRemoteCrossEnter(*cross.sendCrossEnter, 2010);
        EXPECT_EQ(CurrentMode(f.winSm, false), Mode::Peer);
        EXPECT_EQ(CurrentMode(f.macSm, false), Mode::Local);
        f.winSm.ToggleCursorLock(2020);
        EXPECT_EQ(CurrentMode(f.winSm, false), Mode::Off);
        f.macSm.OnAbortOrDisconnect("disconnect");
        EXPECT_EQ(CurrentMode(f.macSm, false), Mode::Off);
    }

    // 52. 全自动三档回报率决策器（有线直通/无线起步/慢升30s冷却/快降/150ms停顿切档/极端即时降档）+ Coalescer 热更新位移守恒
    void TestAdaptivePollingRateControllerAndCoalescerHotSwap()
    {
        using SoftKvm::AdaptivePollingRateController;
        using SoftKvm::LinkPollingInput;
        using SoftKvm::PollingRateTier;

        AdaptivePollingRateController ctrl;
        EXPECT_EQ(ctrl.ActiveTier(), PollingRateTier::Wifi250Hz);
        EXPECT_EQ(ctrl.ActiveWindowUs(), 4000ULL);
        EXPECT_EQ(ctrl.ActiveTierLabel(), std::string_view("250Hz"));

        // (1) 双端有线 -> Direct1000Hz (0us)
        LinkPollingInput wired{};
        wired.localWired = true;
        wired.peerWired = true;
        wired.nowMs = 1000;
        auto dWired = ctrl.Evaluate(wired);
        EXPECT_TRUE(dWired.activeChanged);
        EXPECT_EQ(ctrl.ActiveTier(), PollingRateTier::Direct1000Hz);
        EXPECT_EQ(ctrl.ActiveWindowUs(), 0ULL);
        EXPECT_EQ(ctrl.ActiveTierLabel(), std::string_view("1000Hz-direct"));

        // 本机有线 + 对端未知但 LinkLocal -> 仍保持 Direct1000Hz
        LinkPollingInput linkLocalWired{};
        linkLocalWired.localWired = true;
        linkLocalWired.peerWired = false;
        linkLocalWired.peerUnknown = true;
        linkLocalWired.isLinkLocal = true;
        linkLocalWired.nowMs = 2000;
        ctrl.Evaluate(linkLocalWired);
        EXPECT_EQ(ctrl.ActiveTier(), PollingRateTier::Direct1000Hz);

        // (2) 切无线起步 (sampleCount < 6) -> Wifi250Hz
        ctrl.Reset();
        LinkPollingInput wifiWarmup{};
        wifiWarmup.localWired = false;
        wifiWarmup.peerWired = true;
        wifiWarmup.rttStats = { 5, 3, 3, 5, 0 };
        wifiWarmup.nowMs = 10000;
        ctrl.Evaluate(wifiWarmup);
        EXPECT_EQ(ctrl.ActiveTier(), PollingRateTier::Wifi250Hz);

        // (3) 优质 Wi-Fi (sampleCount >= 6, median <= 6, max <= 15, spikes == 0, RSSI >= -72)
        //     鼠标正在活跃移动 (< 150ms) -> 挂起为 pendingTier，不打断当前滑动
        ctrl.RecordMouseActivity(10950);
        LinkPollingInput wifiGood = wifiWarmup;
        wifiGood.hasWifiRssi = true;
        wifiGood.wifiRssiDbm = -62;
        wifiGood.rttStats = { 6, 4, 5, 12, 0 };
        wifiGood.nowMs = 11000;
        auto dStageUp = ctrl.Evaluate(wifiGood);
        EXPECT_TRUE(!dStageUp.activeChanged);
        EXPECT_EQ(ctrl.ActiveTier(), PollingRateTier::Wifi250Hz);
        EXPECT_TRUE(ctrl.PendingTier().has_value() && *ctrl.PendingTier() == PollingRateTier::Wifi500Hz);

        // 鼠标停顿不足 150ms (11099 - 10950 = 149ms) 不生效；满 150ms (11100) 无感切至 500Hz！
        EXPECT_TRUE(!ctrl.TryApplyPendingOnIdle(11099));
        EXPECT_EQ(ctrl.ActiveTier(), PollingRateTier::Wifi250Hz);
        EXPECT_TRUE(ctrl.TryApplyPendingOnIdle(11100));
        EXPECT_EQ(ctrl.ActiveTier(), PollingRateTier::Wifi500Hz);
        EXPECT_EQ(ctrl.ActiveWindowUs(), 2000ULL);
        EXPECT_EQ(ctrl.ActiveTierLabel(), std::string_view("500Hz"));
        EXPECT_TRUE(!ctrl.PendingTier().has_value());

        // (4) 常规快降信号（如 spikeCount >= 2 / 2.4GHz / AWDL / RSSI < -72 / median > 10）在滑动中先挂起，会话边界生效，并开启 30s 冷却
        ctrl.RecordMouseActivity(12000);
        LinkPollingInput wifiBad = wifiGood;
        wifiBad.rttStats = { 8, 28, 8, 30, 2 }; // spikeCount >= 2
        wifiBad.nowMs = 12050;
        ctrl.Evaluate(wifiBad);
        EXPECT_EQ(ctrl.ActiveTier(), PollingRateTier::Wifi500Hz);
        EXPECT_TRUE(ctrl.PendingTier().has_value() && *ctrl.PendingTier() == PollingRateTier::Wifi250Hz);
        EXPECT_TRUE(ctrl.ApplyPendingOnSessionBoundary());
        EXPECT_EQ(ctrl.ActiveTier(), PollingRateTier::Wifi250Hz);

        // 30s 冷却期内（12050 + 29999 = 42049）即使 RTT 恢复完美也不允许升档；满 30s (42050) 放行升档
        wifiGood.nowMs = 42049;
        ctrl.Evaluate(wifiGood);
        EXPECT_EQ(ctrl.ActiveTier(), PollingRateTier::Wifi250Hz);
        wifiGood.nowMs = 42050;
        ctrl.Evaluate(wifiGood);
        EXPECT_EQ(ctrl.ActiveTier(), PollingRateTier::Wifi500Hz);

        // (5) 物理层退化（RSSI < -72 / 2.4GHz / AWDL）降档
        LinkPollingInput wifiWeakRssi = wifiGood;
        wifiWeakRssi.wifiRssiDbm = -73;
        wifiWeakRssi.nowMs = 50000;
        ctrl.Evaluate(wifiWeakRssi);
        EXPECT_EQ(ctrl.ActiveTier(), PollingRateTier::Wifi250Hz);

        // 重新升回 500Hz 测试极端止损即时降档（不等 150ms 停顿）
        wifiGood.nowMs = 90000;
        ctrl.Evaluate(wifiGood);
        EXPECT_EQ(ctrl.ActiveTier(), PollingRateTier::Wifi500Hz);

        // 极端 RTT 尖峰 (latestMs >= 40) 即便 10ms 前刚移动鼠标也必须即时降档
        ctrl.RecordMouseActivity(90990);
        LinkPollingInput extremeSpike = wifiGood;
        extremeSpike.rttStats = { 10, 42, 6, 42, 1 };
        extremeSpike.nowMs = 91000;
        auto dExtreme = ctrl.Evaluate(extremeSpike);
        EXPECT_TRUE(dExtreme.activeChanged);
        EXPECT_TRUE(dExtreme.appliedImmediately);
        EXPECT_EQ(ctrl.ActiveTier(), PollingRateTier::Wifi250Hz);

        // 再次升回 500Hz 测试 RecordSendDurationMs 1s 内连续 3 次 >= 8ms 即时降档
        wifiGood.nowMs = 130000;
        ctrl.Evaluate(wifiGood);
        EXPECT_EQ(ctrl.ActiveTier(), PollingRateTier::Wifi500Hz);
        ctrl.RecordMouseActivity(131000);
        // 非连续（中间插入一次 1.5ms）不触发
        EXPECT_TRUE(!ctrl.RecordSendDurationMs(9.0, 131010));
        EXPECT_TRUE(!ctrl.RecordSendDurationMs(8.5, 131020));
        EXPECT_TRUE(!ctrl.RecordSendDurationMs(1.5, 131030));
        EXPECT_TRUE(!ctrl.RecordSendDurationMs(9.0, 131040));
        EXPECT_EQ(ctrl.ActiveTier(), PollingRateTier::Wifi500Hz);
        // 连续 3 次 >= 8ms 在 1s 内 -> 即时降档止损！
        EXPECT_TRUE(!ctrl.RecordSendDurationMs(8.2, 131200));
        EXPECT_TRUE(ctrl.RecordSendDurationMs(10.5, 131400));
        EXPECT_EQ(ctrl.ActiveTier(), PollingRateTier::Wifi250Hz);

        // (6) MouseDeltaCoalescer::SetWindowUs 热更新：0us 直通 + 切档过程累计位移 100% 守恒（绝不丢失挂起位移）
        SoftKvm::MouseDeltaCoalescer coalescer(4000ULL);
        int64_t totalAddedX = 0, totalAddedY = 0;
        int64_t totalFlushedX = 0, totalFlushedY = 0;
        auto push = [&](int32_t dx, int32_t dy, uint64_t nowUs) {
            coalescer.AddDelta(dx, dy, nowUs);
            totalAddedX += dx;
            totalAddedY += dy;
            if (coalescer.ShouldFlush(nowUs))
            {
                auto out = coalescer.Flush(nowUs);
                EXPECT_TRUE(out.has_value());
                totalFlushedX += out->first;
                totalFlushedY += out->second;
            }
        };

        push(5, -3, 10000);  // 首包即发 (lastEmit = 10000)
        push(4, 2, 11000);   // 4000us 窗口内挂起
        push(6, -1, 11500);  // 仍挂起 (pending = 10, 1)
        EXPECT_TRUE(coalescer.HasPending());

        // 中途热更新 4000us -> 2000us：不清空 pending，保留 lastEmit = 10000，在 t = 12000 立即满足 2000us 刷出！
        coalescer.SetWindowUs(2000ULL);
        EXPECT_TRUE(coalescer.HasPending());
        EXPECT_TRUE(!coalescer.ShouldFlush(11999));
        EXPECT_TRUE(coalescer.ShouldFlush(12000));
        push(3, 5, 12000);

        // 再次挂起后热更新为 0us（1000Hz 直通）：立刻就绪刷出且每一帧直接吐出
        push(7, -4, 12500);
        EXPECT_TRUE(coalescer.HasPending());
        coalescer.SetWindowUs(0ULL);
        EXPECT_TRUE(coalescer.ShouldFlush(12500));
        auto directOut = coalescer.Flush(12500);
        EXPECT_TRUE(directOut.has_value());
        totalFlushedX += directOut->first;
        totalFlushedY += directOut->second;
        push(-2, 9, 12600); // 0us 直通立刻刷出
        EXPECT_TRUE(!coalescer.HasPending());
        EXPECT_EQ(totalFlushedX, totalAddedX);
        EXPECT_EQ(totalFlushedY, totalAddedY);
    }

    // 53. LocalSeamWarp 门控精修：ArmedLocal 不再静音本机异构 PPI 多屏接缝重映射
    void TestLocalSeamWarpNotSuppressedInArmedLocal()
    {
        EXPECT_TRUE(!LocalSeamWarp::IsSuppressedBySoftKvm(SoftKvm::KvmState::Locked));
        EXPECT_TRUE(!LocalSeamWarp::IsSuppressedBySoftKvm(SoftKvm::KvmState::BlockedNoPeerDisplay));
        EXPECT_TRUE(!LocalSeamWarp::IsSuppressedBySoftKvm(SoftKvm::KvmState::ArmedLocal));
        EXPECT_TRUE(LocalSeamWarp::IsSuppressedBySoftKvm(SoftKvm::KvmState::CrossedToPeer));
        EXPECT_TRUE(LocalSeamWarp::IsSuppressedBySoftKvm(SoftKvm::KvmState::ControlledByPeer));

        // 端到端验证：ArmedLocal 常驻激活态下，本机两块异构 PPI 显示器之间正常触发本地重映射；
        // 但 CrossedToPeer 或显式 isHittingCrossDeviceSeam=true 时立即让位
        LocalSeamWarp::LocalSeamDisplay left{};
        left.hostId = "win-local"; left.displayKey = "disp-27";
        left.boundsX = 0.0; left.boundsY = 0.0; left.boundsW = 2560.0; left.boundsH = 1440.0;
        left.xMm = 0.0; left.yMm = 0.0; left.widthMm = 597.0; left.heightMm = 336.0;
        left.isActive = true;

        LocalSeamWarp::LocalSeamDisplay right{};
        right.hostId = "win-local"; right.displayKey = "disp-14";
        right.boundsX = 2560.0; right.boundsY = 0.0; right.boundsW = 1920.0; right.boundsH = 1200.0;
        right.xMm = 597.0; right.yMm = 70.0; right.widthMm = 302.0; right.heightMm = 189.0;
        right.isActive = true;

        LocalSeamWarp::LocalSeamWarpEngine engine("win-local", { left, right });
        EXPECT_TRUE(!engine.ProcessCursorMove({ 2550.0, 720.0 }, 1000, SoftKvm::KvmState::ArmedLocal).has_value());
        auto armedWarp = engine.ProcessCursorMove({ 2562.0, 720.0 }, 1010, SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(armedWarp.has_value());
        EXPECT_EQ(armedWarp->sourceDisplayKey, std::string("disp-27"));
        EXPECT_EQ(armedWarp->targetDisplayKey, std::string("disp-14"));

        // 命中跨机共享边或 CrossedToPeer 时立即静音让位
        EXPECT_TRUE(!engine.ProcessCursorMove({ 2550.0, 720.0 }, 1200, SoftKvm::KvmState::ArmedLocal, /*isHittingCrossDeviceSeam=*/true).has_value());
        EXPECT_TRUE(!engine.ProcessCursorMove({ 2562.0, 720.0 }, 1210, SoftKvm::KvmState::CrossedToPeer).has_value());
    }

    // 54. M7: 显式 peerOs 对同构/异构修饰键直通与互换的决定性行为（不依赖启发式猜测）
    void TestExplicitPeerOsDeterminesModifierPassthrough()
    {
        // 显式 peerOs == "windows"（同构）：Alt/Win/Ctrl 全部原样透传
        EXPECT_TRUE(!SoftKvm::ShouldSwapPeerModifiers("windows", "windows"));
        EXPECT_EQ(
            SoftKvm::ApplyPeerModifierMap(SoftKvm::HidUsage::kLeftGui, "windows", "windows"),
            SoftKvm::HidUsage::kLeftGui);
        EXPECT_EQ(
            SoftKvm::ApplyPeerModifierMap(SoftKvm::HidUsage::kLeftAlt, "windows", "windows"),
            SoftKvm::HidUsage::kLeftAlt);
        EXPECT_EQ(
            SoftKvm::ApplyPeerModifierMap(SoftKvm::HidUsage::kRightGui, "windows", "windows"),
            SoftKvm::HidUsage::kRightGui);
        EXPECT_EQ(
            SoftKvm::ApplyPeerModifierMap(SoftKvm::HidUsage::kLeftControl, "windows", "windows"),
            SoftKvm::HidUsage::kLeftControl);

        // 显式 peerOs == "macos"（异构）：Alt/Option <-> Win/Cmd 对称互换
        EXPECT_TRUE(SoftKvm::ShouldSwapPeerModifiers("windows", "macos"));
        EXPECT_EQ(
            SoftKvm::ApplyPeerModifierMap(SoftKvm::HidUsage::kLeftGui, "windows", "macos"),
            SoftKvm::HidUsage::kLeftAlt);
        EXPECT_EQ(
            SoftKvm::ApplyPeerModifierMap(SoftKvm::HidUsage::kLeftAlt, "windows", "macos"),
            SoftKvm::HidUsage::kLeftGui);
        EXPECT_EQ(
            SoftKvm::ApplyPeerModifierMap(SoftKvm::HidUsage::kRightGui, "windows", "macos"),
            SoftKvm::HidUsage::kRightAlt);

        // peerOs 为空（尚未绑定或断连/解绑清理后）：安全回退至异构互换，绝不启发式误判为 Windows
        EXPECT_TRUE(SoftKvm::ShouldSwapPeerModifiers("windows", ""));
        EXPECT_EQ(
            SoftKvm::ApplyPeerModifierMap(SoftKvm::HidUsage::kLeftGui, "windows", ""),
            SoftKvm::HidUsage::kLeftAlt);
        EXPECT_EQ(
            SoftKvm::ApplyPeerModifierMap(SoftKvm::HidUsage::kLeftAlt, "windows", ""),
            SoftKvm::HidUsage::kLeftGui);
    }

    // 55. InputServiceProtocol <-> SoftKvmProtocol 协议常量、热键策略与键鼠编解码协同验证
    void TestInputServiceProtocolAndSoftKvmAlignment()
    {
        namespace IS = MiDisplay::InputService;

        // 1. 自注入回环豁免魔数与修饰键掩码 100% 对齐
        EXPECT_EQ(SoftKvm::kSelfInjectedExtraInfo, IS::kSelfInjectedExtraInfo);
        EXPECT_EQ(SoftKvm::kTriggerModCtrl, IS::kModCtrl);
        EXPECT_EQ(SoftKvm::kTriggerModAlt, IS::kModAlt);
        EXPECT_EQ(SoftKvm::kTriggerModShift, IS::kModShift);
        EXPECT_EQ(SoftKvm::kTriggerModWin, IS::kModWin);
        EXPECT_EQ(SoftKvm::kTriggerModMask, IS::kModMask);
        EXPECT_EQ(SoftKvm::kEmergencyEscWindowMs, IS::kEmergencyEscWindowMs);

        // 2. SoftKvmConfig Toggle 快捷键下发至 ControllerHookPolicyEngine 后精确匹配且不泄漏按键
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.role = SoftKvm::KvmRole::Controller;
        SoftKvm::NormalizeToggleHotkey(cfg);

        IS::UpdateCapturePolicyPayload policy{};
        policy.mode = IS::CaptureMode::Idle;
        policy.hookRelayEnabled = true;
        policy.toggleVk = cfg.toggleVk;
        policy.toggleModifiersMask = cfg.toggleModMask & IS::kModMask;

        IS::ControllerHookPolicyEngine hookPolicy;
        hookPolicy.ApplyPolicy(policy);

        // 模拟按下 Ctrl + Alt + K（默认 Toggle 快捷键）
        IS::RawKeyInput kCtrl{};
        kCtrl.vk = IS::kVkLControl;
        kCtrl.isKeyDown = true;
        kCtrl.timestampMs = 100;
        EXPECT_TRUE(!hookPolicy.OnKey(kCtrl).emitEvent);

        IS::RawKeyInput kAlt{};
        kAlt.vk = IS::kVkLMenu;
        kAlt.isKeyDown = true;
        kAlt.timestampMs = 105;
        EXPECT_TRUE(!hookPolicy.OnKey(kAlt).emitEvent);

        IS::RawKeyInput kMain{};
        kMain.vk = cfg.toggleVk;
        kMain.isKeyDown = true;
        kMain.timestampMs = 110;
        auto const dec = hookPolicy.OnKey(kMain);
        EXPECT_TRUE(dec.consume);
        EXPECT_TRUE(dec.emitEvent);
        EXPECT_EQ(dec.event.kind, IS::HookEventKind::ToggleHotkeyTriggered);
        EXPECT_TRUE(cfg.MatchesToggleHotkey(dec.event.flags, static_cast<uint16_t>(dec.event.code)));

        // 3. CrossedToPeer 下 HookEvent(KeyDown/KeyUp) <-> HidKeyMap <-> InjectBatchPayload 端到端往返
        policy.mode = IS::CaptureMode::CrossedToPeer;
        policy.clipEnabled = true;
        hookPolicy.ApplyPolicy(policy);

        // 扩展键 RightArrow (vk=0x27, scan=0x4D, extended=true)
        IS::RawKeyInput rightArrow{};
        rightArrow.vk = 0x27u;
        rightArrow.scanCode = 0x4Du;
        rightArrow.isKeyDown = true;
        rightArrow.isExtended = true;
        rightArrow.timestampMs = 200;
        auto const keyDec = hookPolicy.OnKey(rightArrow);
        EXPECT_TRUE(keyDec.consume);
        EXPECT_TRUE(keyDec.emitEvent);
        EXPECT_EQ(keyDec.event.kind, IS::HookEventKind::KeyDown);
        EXPECT_TRUE((keyDec.event.flags & IS::kHookKeyFlagExtended) != 0u);

        auto const hidOpt = SoftKvm::Win32ToHid(
            static_cast<uint16_t>(keyDec.event.dx & 0xFFFF),
            (keyDec.event.flags & IS::kHookKeyFlagExtended) != 0u,
            static_cast<uint16_t>(keyDec.event.code));
        EXPECT_TRUE(hidOpt.has_value());
        EXPECT_EQ(*hidOpt, 0x004Fu); // RightArrow HID

        IS::InjectBatchPayload batch{};
        batch.sessionId = 42u;
        batch.requestCursorSample = true;
        batch.opCount = 2u;
        batch.ops[0] = IS::InjectOp{ IS::InjectOpKind::MoveRelative, 12, -5, 0, 0u };
        batch.ops[1] = IS::InjectOp{ IS::InjectOpKind::KeyHid, static_cast<int32_t>(*hidOpt), 1, 0, 1u };

        std::vector<uint8_t> encoded;
        EXPECT_TRUE(IS::EncodeInjectBatch(batch, encoded));
        IS::InjectBatchPayload decoded{};
        EXPECT_TRUE(IS::DecodeInjectBatch(encoded, decoded));
        EXPECT_EQ(decoded, batch);

        auto const winSpec = SoftKvm::HidToWin32(static_cast<uint16_t>(decoded.ops[1].param1));
        EXPECT_TRUE(winSpec.has_value());
        EXPECT_EQ(winSpec->scanCode, 0x4Du);
        EXPECT_TRUE(winSpec->extended);
    }

    // 56. DesktopSwitchPolicy 与 SecureDesktopEscapeDetector 联动：服务在线抑制 UAC 误弹回，离线保留安全逃生
    void TestInputServiceDesktopSwitchPolicyAndSecureDesktopCoordination()
    {
        namespace IS = MiDisplay::InputService;

        SoftKvm::SecureDesktopEscapeDetector det;

        // 场景 A：系统输入服务在线且已附着 Winlogon 桌面 -> 抑制旧版 secure_desktop_uac 检测
        bool const allowWhenServiceAttached = IS::DesktopSwitchPolicy::ShouldAllowLegacySecureDesktopEscape(
            /*serviceConnected=*/true,
            /*desktopAttached=*/true,
            IS::DesktopKind::Winlogon);
        EXPECT_TRUE(!allowWhenServiceAttached);
        if (!allowWhenServiceAttached)
        {
            det.Reset();
        }
        EXPECT_EQ(det.ConsecutiveFailures(), 0u);

        // 场景 B：系统输入服务已连接但尚未附着桌面（或服务离线）-> 允许旧版安全桌面逃生检测并触发
        EXPECT_TRUE(IS::DesktopSwitchPolicy::ShouldAllowLegacySecureDesktopEscape(true, false, IS::DesktopKind::Winlogon));
        EXPECT_TRUE(IS::DesktopSwitchPolicy::ShouldAllowLegacySecureDesktopEscape(false, false, IS::DesktopKind::Winlogon));

        bool escaped = false;
        for (uint64_t t = 1000; t <= 1120; t += 20)
        {
            if (IS::DesktopSwitchPolicy::ShouldAllowLegacySecureDesktopEscape(false, false, IS::DesktopKind::Winlogon))
            {
                if (det.Observe(SoftKvm::KvmState::ControlledByPeer, /*cursorOk=*/false, /*desktopOk=*/false, t))
                {
                    escaped = true;
                    break;
                }
            }
        }
        EXPECT_TRUE(escaped);
    }

    // 57. DesktopSwitchPolicy::EvaluateSessionLock 与 SoftKvmStateMachine 锁屏协同验证
    void TestInputServiceSessionLockPolicyAndStateMachineCoordination()
    {
        namespace IS = MiDisplay::InputService;

        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-disp";
        macDisp.isActive = true;
        macDisp.boundsX = 0.0;
        macDisp.boundsY = 0.0;
        macDisp.boundsW = 2560.0;
        macDisp.boundsH = 1440.0;
        macDisp.orientedWidthMm = 597.0;
        macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-disp";
        winDisp.isActive = true;
        winDisp.boundsX = 0.0;
        winDisp.boundsY = 0.0;
        winDisp.boundsW = 1920.0;
        winDisp.boundsH = 1080.0;
        winDisp.orientedWidthMm = 597.0;
        winDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host";
        winTopo.os = "windows";
        winTopo.activeDisplayCount = 1;
        winTopo.displays = { winDisp };

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host";
        macTopo.os = "macos";
        macTopo.activeDisplayCount = 1;
        macTopo.displays = { macDisp };

        auto layout = PeerLayout::MakeDefaultLayout("mac-host", macDisp, "win-host", winDisp, 1000);

        // 1) 被控端 + 服务在线：锁屏仅清拖拽/校准并 KeyUpSweep，不中止受控会话（允许 Mac 跨入解锁 Windows）
        SoftKvm::SoftKvmStateMachine controlledSm;
        SoftKvm::SoftKvmConfig controlledCfg{};
        controlledCfg.enabled = true;
        controlledCfg.role = SoftKvm::KvmRole::Controlled;
        controlledSm.Configure(controlledCfg, "win-host");
        controlledSm.UpdateContext(true, winTopo, macTopo, layout);

        SoftKvm::KvmCrossEnterMessage enter{};
        enter.sessionId = 88u;
        enter.fromHostId = "mac-host";
        enter.targetDisplayKey = "win-disp";
        enter.entryX = 12.0;
        enter.entryY = 540.0;
        (void)controlledSm.OnRemoteCrossEnter(enter, 1000u);
        EXPECT_EQ(controlledSm.State(), SoftKvm::KvmState::PooledLocalFocus);

        auto const lockOnline = IS::DesktopSwitchPolicy::EvaluateSessionLock(
            controlledSm.State() == SoftKvm::KvmState::PooledRemoteFocus,
            controlledSm.State() == SoftKvm::KvmState::PooledLocalFocus,
            /*serviceConnected=*/true);
        EXPECT_TRUE(!lockOnline.unlockAndAbortController);
        EXPECT_TRUE(lockOnline.abortDragAndCalibration);
        EXPECT_TRUE(lockOnline.sendKeyUpSweep);
        EXPECT_TRUE(!lockOnline.abortControlledSession);
        // 保持 PooledLocalFocus 会话不中断（允许对端跨入解锁 Windows）
        EXPECT_EQ(controlledSm.State(), SoftKvm::KvmState::PooledLocalFocus);

        // 2) 本地焦点 + 服务离线：锁屏必须中止合体会话回到 Locked
        auto const lockOffline = IS::DesktopSwitchPolicy::EvaluateSessionLock(
            controlledSm.State() == SoftKvm::KvmState::PooledRemoteFocus,
            controlledSm.State() == SoftKvm::KvmState::PooledLocalFocus,
            /*serviceConnected=*/false);
        EXPECT_TRUE(lockOffline.abortControlledSession);
        if (lockOffline.abortControlledSession)
        {
            (void)controlledSm.OnAbortOrDisconnect("session_lock");
        }
        EXPECT_EQ(controlledSm.State(), SoftKvm::KvmState::Locked);

        // 3) 主控端 CrossedToPeer + 服务在线：锁屏仍必须立刻解锁并退出 CrossedToPeer
        SoftKvm::SoftKvmStateMachine controllerSm;
        SoftKvm::SoftKvmConfig controllerCfg{};
        controllerCfg.enabled = true;
        controllerCfg.role = SoftKvm::KvmRole::Controller;
        controllerSm.Configure(controllerCfg, "win-host");
        controllerSm.UpdateContext(true, winTopo, macTopo, layout);
        (void)controllerSm.ToggleCrossingMode(2000);
        EXPECT_EQ(controllerSm.State(), SoftKvm::KvmState::ArmedLocal);
        (void)controllerSm.OnLocalCursorAt(10.0, 540.0, -5, 0, 2010, 2010, false);
        auto crossFx = controllerSm.OnLocalCursorAt(0.0, 540.0, -10, 0, 2020, 2020, false);
        EXPECT_TRUE(crossFx.sendCrossEnter.has_value());
        EXPECT_EQ(controllerSm.State(), SoftKvm::KvmState::CrossedToPeer);

        auto const lockController = IS::DesktopSwitchPolicy::EvaluateSessionLock(
            controllerSm.State() == SoftKvm::KvmState::CrossedToPeer,
            controllerSm.State() == SoftKvm::KvmState::ControlledByPeer,
            /*serviceConnected=*/true);
        EXPECT_TRUE(lockController.unlockAndAbortController);
        if (lockController.unlockAndAbortController)
        {
            auto abortFx = controllerSm.OnAbortOrDisconnect("session_lock");
            EXPECT_TRUE(abortFx.setLocalCursorLocked.has_value());
            EXPECT_TRUE(!(*abortFx.setLocalCursorLocked));
        }
        EXPECT_EQ(controllerSm.State(), SoftKvm::KvmState::Locked);
    }

    // 59. Symmetric KVM v2 (§5.4 & §8.3.1): Golden Vectors 1, 2, 3 逐字节校验 + v1 8+12N 兼容 + 0x01/0x02 微秒心跳兼容
    void TestSymmetricV2GoldenVectorsAndLegacyCompat()
    {
        // 操作码注册校验：KvmClockSync == 0x35，不触碰 0x40..0x46 音频协议号
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::KvmClockSync), 0x35u);

        // === Golden Vector 1: 0x35 KvmClockSync Pong 完整帧（12B 帧头 + 25B 负载 = 37 字节）===
        {
            PeerProtocol::KvmClockSyncPacket pkt{};
            pkt.kind = PeerProtocol::kKvmClockSyncKindPong; // 1
            pkt.t1MonoUs = 1'000'000'000LL;
            pkt.t2MonoUs = 1'500'000'220LL;
            pkt.t3MonoUs = 1'500'000'240LL;
            auto payload = PeerProtocol::EncodeKvmClockSync(pkt);
            EXPECT_EQ(payload.size(), 25u);

            std::string const expectedPayloadHex =
                "01000000003b9aca000000000059682fdc0000000059682ff0";
            EXPECT_EQ(PeerProtocol::BytesToHex(payload), expectedPayloadHex);

            auto wire = PeerProtocol::EncodePlainFrame(
                PeerProtocol::PeerMessageType::KvmClockSync,
                payload.data(),
                payload.size(),
                /*streamId=*/0u,
                /*seqLow32=*/42u,
                /*flags=*/0u);
            EXPECT_TRUE(wire.has_value());
            EXPECT_EQ(wire->size(), 37u);
            std::string const expectedHeaderHex = "00000019350000000000002a";
            EXPECT_EQ(PeerProtocol::BytesToHex(wire->data(), 12u), expectedHeaderHex);
            EXPECT_EQ(PeerProtocol::BytesToHex(wire->data(), wire->size()), expectedHeaderHex + expectedPayloadHex);

            auto decodedFrame = PeerProtocol::DecodePlainFrame(wire->data(), wire->size());
            EXPECT_TRUE(decodedFrame.has_value());
            EXPECT_EQ(decodedFrame->header.msgType, PeerProtocol::PeerMessageType::KvmClockSync);
            EXPECT_EQ(decodedFrame->header.seqLow32, 42u);
            auto decodedPkt = PeerProtocol::DecodeKvmClockSync(decodedFrame->payload);
            EXPECT_TRUE(decodedPkt.has_value());
            EXPECT_EQ(*decodedPkt, pkt);

            // 非法长度与非法 kind 必须拒绝
            EXPECT_TRUE(!PeerProtocol::DecodeKvmClockSync(payload.data(), 24u).has_value());
            auto badKind = payload;
            badKind[0] = 0x02u;
            EXPECT_TRUE(!PeerProtocol::DecodeKvmClockSync(badKind).has_value());

            // Golden Vector 1 校准数学期望断言
            PeerProtocol::PeerClockSync clk;
            EXPECT_TRUE(clk.RecordPong(pkt.t1MonoUs, pkt.t2MonoUs, pkt.t3MonoUs, 1'000'000'460LL));
            EXPECT_TRUE(clk.IsSynchronized());
            EXPECT_EQ(clk.MinRttUs(), 440LL);
            EXPECT_EQ(clk.PeerMinusLocalOffsetUs(), 500'000'000LL);
            EXPECT_EQ(clk.EpsilonUs(), 250LL);
        }

        // === Golden Vector 2: 0x32 KvmInputBatch v2 带时标与租约尾部完整帧（N=2，负载 60B）===
        {
            SoftKvm::KvmInputBatch batch{};
            batch.sessionId = 0x00010007u; // 65543
            batch.batchFlags = static_cast<uint16_t>(
                SoftKvm::kBatchFlagSwapCmdCtrl
                | SoftKvm::kBatchFlagCrossingArmedOnRemote
                | SoftKvm::kBatchFlagHasTimingTrailer
                | SoftKvm::kBatchFlagMotionLeaseClaim
                | SoftKvm::kBatchFlagSenderClockSynced); // 0x003E
            EXPECT_EQ(batch.batchFlags, 0x003Eu);

            batch.events.push_back(SoftKvm::KvmInputRecord::MakeMouseMove(12, -5));
            batch.events.push_back(SoftKvm::KvmInputRecord::MakeKeyEvent(0x0004u, true, false));

            SoftKvm::KvmInputBatchTimingTrailer trailer{};
            trailer.baseUnifiedTsUs = 2'400'500'000LL;
            trailer.leaseStartUnifiedTsUs = 2'400'500'000LL;
            trailer.firstSourceSeq = 1024u;
            trailer.relOffsetUs = { 0u, 350u };
            batch.timingTrailer = trailer;

            auto payload = SoftKvm::EncodeKvmInputBatch(batch);
            EXPECT_TRUE(payload.has_value());
            EXPECT_EQ(payload->size(), 60u);

            std::string const expectedPayloadHex =
                "000100070002003e"
                "010000000000000cfffffffb"
                "040100040000000000000000"
                "000000008f14b920"
                "000000008f14b920"
                "00000400"
                "00000000"
                "0000015e";
            EXPECT_EQ(PeerProtocol::BytesToHex(payload->data(), payload->size()), expectedPayloadHex);

            auto wire = PeerProtocol::EncodePlainFrame(
                PeerProtocol::PeerMessageType::KvmInputBatch,
                payload->data(),
                payload->size(),
                /*streamId=*/0u,
                /*seqLow32=*/108u,
                /*flags=*/0u);
            EXPECT_TRUE(wire.has_value());
            std::string const expectedHeaderHex = "0000003c320000000000006c";
            EXPECT_EQ(PeerProtocol::BytesToHex(wire->data(), 12u), expectedHeaderHex);

            auto decoded = SoftKvm::DecodeKvmInputBatch(payload->data(), payload->size());
            EXPECT_TRUE(decoded.has_value());
            EXPECT_EQ(*decoded, batch);
            EXPECT_TRUE(decoded->HasTimingTrailer());
            EXPECT_TRUE(decoded->IsMotionLeaseClaim());
            EXPECT_TRUE(decoded->IsSenderClockSynced());
            EXPECT_EQ(decoded->EventUnifiedTsUs(0).value_or(-1), 2'400'500'000LL);
            EXPECT_EQ(decoded->EventSourceSeq(0).value_or(0u), 1024u);
            EXPECT_EQ(decoded->events[0].valX, 12);
            EXPECT_EQ(decoded->events[0].valY, -5);
            EXPECT_EQ(decoded->EventUnifiedTsUs(1).value_or(-1), 2'400'500'350LL);
            EXPECT_EQ(decoded->EventSourceSeq(1).value_or(0u), 1025u);
            EXPECT_EQ(decoded->events[1].code, 0x0004u);
            EXPECT_TRUE((decoded->events[1].argU8 & SoftKvm::kKeyArgDownBit) != 0u);

            // 严格长度校验：v2 截断 1 字节或多余 1 字节必须拒绝；v1 (0x0008==0) 严格兼容 8+12N
            EXPECT_TRUE(!SoftKvm::DecodeKvmInputBatch(payload->data(), payload->size() - 1u).has_value());
            auto extraV2 = *payload;
            extraV2.push_back(0x00u);
            EXPECT_TRUE(!SoftKvm::DecodeKvmInputBatch(extraV2.data(), extraV2.size()).has_value());

            SoftKvm::KvmInputBatch v1{};
            v1.sessionId = 7u;
            v1.batchFlags = SoftKvm::kBatchFlagSwapCmdCtrl;
            v1.events.push_back(SoftKvm::KvmInputRecord::MakeKeyEvent(0x0004u, true, false));
            auto v1Bytes = SoftKvm::EncodeKvmInputBatch(v1);
            EXPECT_TRUE(v1Bytes.has_value() && v1Bytes->size() == 8u + 12u);
            auto v1Dec = SoftKvm::DecodeKvmInputBatch(v1Bytes->data(), v1Bytes->size());
            EXPECT_TRUE(v1Dec.has_value() && !v1Dec->HasTimingTrailer() && *v1Dec == v1);
        }

        // === Golden Vector 3: 0x34 KvmControlSync 对称合体开启 JSON + Mac 一步切入 PooledRemoteFocus ===
        {
            std::string_view const gv3Json =
                R"({"sessionId":19,"action":"crossing_mode_sync","targetDisplayKey":"","crossingActive":true,"cursorLockedOnPeer":false,"reason":"toggle_on","epochMs":1766047512340,"pollingHz":1000,"kvmSymVer":2,"writerHostId":"b8c4e1a0-72f1-4d9a-9c10-001122334455","initiatorHostId":"b8c4e1a0-72f1-4d9a-9c10-001122334455","activeFocusHostId":"b8c4e1a0-72f1-4d9a-9c10-001122334455"})";
            auto parsed = SoftKvm::ParseKvmControlSync(gv3Json);
            EXPECT_TRUE(parsed.has_value());
            EXPECT_EQ(parsed->sessionId, 19u);
            EXPECT_EQ(parsed->action, std::string("crossing_mode_sync"));
            EXPECT_TRUE(parsed->crossingActive.value_or(false));
            EXPECT_TRUE(!parsed->cursorLockedOnPeer.value_or(true));
            EXPECT_EQ(parsed->reason, std::string("toggle_on"));
            EXPECT_EQ(parsed->epochMs, 1766047512340LL);
            EXPECT_EQ(parsed->pollingHz, 1000);
            EXPECT_EQ(parsed->kvmSymVer.value_or(0), 2);
            EXPECT_EQ(parsed->writerHostId.value_or(""), std::string("b8c4e1a0-72f1-4d9a-9c10-001122334455"));
            EXPECT_EQ(parsed->initiatorHostId.value_or(""), std::string("b8c4e1a0-72f1-4d9a-9c10-001122334455"));
            EXPECT_EQ(parsed->activeFocusHostId.value_or(""), std::string("b8c4e1a0-72f1-4d9a-9c10-001122334455"));

            // 序列化再反序列化 100% 等价
            auto roundTrip = SoftKvm::ParseKvmControlSync(SoftKvm::SerializeKvmControlSync(*parsed));
            EXPECT_TRUE(roundTrip.has_value() && *roundTrip == *parsed);

            // Mac (a111...) 收到来自 Win (b8c4...) 的 Golden Vector 3 -> 直接从 Locked 一步切入 PooledRemoteFocus 并隐藏停泊光标！
            SoftKvm::SoftKvmStateMachine macSm;
            SoftKvm::SoftKvmConfig macCfg{};
            macCfg.enabled = true;
            macSm.Configure(macCfg, "a1111111-1111-4111-8111-111111111111", "macos");
            macSm.SetPeerIdentity("b8c4e1a0-72f1-4d9a-9c10-001122334455", "windows");
            PeerProtocol::PeerDisplayDescriptor gvMacDisp{};
            gvMacDisp.displayKey = "mac-1"; gvMacDisp.isActive = true;
            gvMacDisp.boundsX = 0; gvMacDisp.boundsY = 0; gvMacDisp.boundsW = 2560; gvMacDisp.boundsH = 1440;
            gvMacDisp.orientedWidthMm = 597.0; gvMacDisp.orientedHeightMm = 336.0;
            PeerProtocol::PeerDisplayDescriptor gvWinDisp{};
            gvWinDisp.displayKey = "win-1"; gvWinDisp.isActive = true;
            gvWinDisp.boundsX = 0; gvWinDisp.boundsY = 0; gvWinDisp.boundsW = 1920; gvWinDisp.boundsH = 1080;
            gvWinDisp.orientedWidthMm = 597.0; gvWinDisp.orientedHeightMm = 336.0;
            PeerProtocol::PeerHostTopology gvMacTopo{};
            gvMacTopo.hostId = "a1111111-1111-4111-8111-111111111111"; gvMacTopo.os = "macos";
            gvMacTopo.activeDisplayCount = 1; gvMacTopo.displays = { gvMacDisp };
            PeerProtocol::PeerHostTopology gvWinTopo{};
            gvWinTopo.hostId = "b8c4e1a0-72f1-4d9a-9c10-001122334455"; gvWinTopo.os = "windows";
            gvWinTopo.activeDisplayCount = 1; gvWinTopo.displays = { gvWinDisp };
            auto gvLayout = PeerLayout::MakeDefaultLayout(
                gvMacTopo.hostId, gvMacDisp, gvWinTopo.hostId, gvWinDisp, 1766047510000LL);
            macSm.UpdateContext(true, gvMacTopo, gvWinTopo, gvLayout);
            EXPECT_EQ(macSm.State(), SoftKvm::KvmState::Locked);

            auto fx = macSm.OnRemoteControlSync(*parsed, 1766047512340ULL);
            EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_EQ(macSm.CurrentPoolMode(), SoftKvm::PoolMode::PooledOpen);
            EXPECT_EQ(macSm.ActiveFocusHostId(), std::string("b8c4e1a0-72f1-4d9a-9c10-001122334455"));
            EXPECT_EQ(macSm.ActiveSessionId(), 19u);
            EXPECT_TRUE(fx.setLocalCursorLocked.value_or(false));
            EXPECT_TRUE(fx.hideAndParkLocalCursor.value_or(false));
            EXPECT_TRUE(fx.crossingActiveChanged.value_or(false));
        }

        // === 0x01 / 0x02 Heartbeat 可选微秒字段扩展与旧版 JSON 100% 兼容 ===
        {
            std::string const legacyPing = PeerProtocol::SerializeHeartbeat(1700000001000LL);
            EXPECT_TRUE(legacyPing.find("kvmSymVer") == std::string::npos);
            auto lp = PeerProtocol::ParseHeartbeatPing(legacyPing);
            EXPECT_TRUE(lp.has_value() && lp->tsMs == 1700000001000LL && !lp->kvmSymVer.has_value() && !lp->t1MonoUs.has_value());

            std::string const v2Ping = PeerProtocol::SerializeHeartbeat(1700000001000LL, 2, 123456789LL);
            auto vp = PeerProtocol::ParseHeartbeatPing(v2Ping);
            EXPECT_TRUE(vp.has_value() && vp->kvmSymVer == 2 && vp->t1MonoUs == 123456789LL);

            std::string const legacyPong = PeerProtocol::SerializeHeartbeatPong(1700000001005LL, 1700000001000LL);
            EXPECT_TRUE(legacyPong.find("kvmSymVer") == std::string::npos);
            auto lpo = PeerProtocol::ParseHeartbeatPong(legacyPong);
            EXPECT_TRUE(lpo.has_value() && lpo->echoTsMs == 1700000001000LL && !lpo->kvmSymVer.has_value());

            std::string const v2Pong = PeerProtocol::SerializeHeartbeatPong(
                1700000001005LL, 1700000001000LL, 2, 1000LL, 2500LL, 2510LL);
            auto vpo = PeerProtocol::ParseHeartbeatPong(v2Pong);
            EXPECT_TRUE(vpo.has_value() && vpo->kvmSymVer == 2 && vpo->t1MonoUs == 1000LL && vpo->t2MonoUs == 2500LL && vpo->t3MonoUs == 2510LL);
        }
    }

    // 60. Symmetric KVM v2 (§2.2 & §8.3.2): PeerClockSync 16 样本最低 RTT 滤波、三档 ε 钳位与统一时间轴映射
    void TestSymmetricV2PeerClockSyncMinRttFilterAndTimeline()
    {
        PeerProtocol::PeerClockSync clk;
        EXPECT_TRUE(!clk.IsSynchronized());
        EXPECT_EQ(clk.EpsilonUs(), 2'000LL); // 未同步冷启动默认值

        // 非法样本过滤：t3 < t2、rtt < 0、窗空时 >500ms 拒绝、窗空时 <=500ms 允许
        EXPECT_TRUE(!clk.RecordPong(1000, 2000, 1999, 1500));
        EXPECT_TRUE(!clk.RecordPong(1000, 2000, 2600, 1500)); // rtt = 500 - 600 < 0
        EXPECT_TRUE(!clk.RecordPong(0, 100, 100, 500'001));  // > 500ms bootstrap 拒绝
        EXPECT_TRUE(clk.RecordPong(0, 250'000, 250'000, 500'000)); // 窗空允许 500ms
        EXPECT_TRUE(!clk.RecordPong(0, 100, 100, 200'001));  // 窗非空时 > 200ms 拒绝

        // 注入 16 组带随机正向排队尖峰 (+500..+18,000 us) 的合成样本，第 9 组为最小 RTT = 600 us (trueOffset = +750,000)
        clk.Reset();
        int64_t const trueOffset = 750'000LL;
        int64_t const spikes[16] = {
            4200, 18000, 1500, 9200, 3100, 12400, 700, 6600,
            600,  11000, 2800, 500,  8900, 14200, 2100, 3900
        };
        // 注意：第 12 个样本 (idx 11) RTT = 500us 为全窗最小！第 15 个后再灌相同最小 RTT = 500us 应取最新偏移
        for (int i = 0; i < 16; ++i)
        {
            int64_t const t1 = 10'000'000LL + i * 250'000LL;
            int64_t const rtt = spikes[i];
            int64_t const asymError = (i == 11) ? 0LL : (rtt / 3LL);
            int64_t const t2 = t1 + trueOffset + rtt / 2LL + asymError;
            int64_t const t3 = t2 + 15LL;
            int64_t const t4 = t1 + rtt + 15LL;
            EXPECT_TRUE(clk.RecordPong(t1, t2, t3, t4));
        }
        EXPECT_EQ(clk.SampleCount(), 16u);
        EXPECT_EQ(clk.MinRttUs(), 500LL);
        EXPECT_EQ(clk.PeerMinusLocalOffsetUs(), trueOffset);
        EXPECT_EQ(clk.EpsilonUs(), 250LL);

        // 同最小 RTT 取最新样本断言
        {
            int64_t const t1 = 20'000'000LL;
            int64_t const newOffset = 750'080LL;
            int64_t const t2 = t1 + newOffset + 250LL;
            int64_t const t3 = t2 + 10LL;
            int64_t const t4 = t1 + 510LL; // rtt = 500us tie!
            EXPECT_TRUE(clk.RecordPong(t1, t2, t3, t4));
            EXPECT_EQ(clk.MinRttUs(), 500LL);
            EXPECT_EQ(clk.PeerMinusLocalOffsetUs(), newOffset);
        }

        // 三档 RTT 误差窗 ε 精确断言：100us -> 250us, 1600us -> 800us, 20,000us -> 4000us
        {
            PeerProtocol::PeerClockSync c100;
            EXPECT_TRUE(c100.RecordPong(1000, 1050, 1060, 1110)); // rtt = 100
            EXPECT_EQ(c100.MinRttUs(), 100LL);
            EXPECT_EQ(c100.EpsilonUs(), 250LL);

            PeerProtocol::PeerClockSync c1600;
            EXPECT_TRUE(c1600.RecordPong(1000, 1800, 1820, 2620)); // rtt = 1600
            EXPECT_EQ(c1600.MinRttUs(), 1600LL);
            EXPECT_EQ(c1600.EpsilonUs(), 800LL);

            PeerProtocol::PeerClockSync c20k;
            EXPECT_TRUE(c20k.RecordPong(1000, 11000, 11020, 21020)); // rtt = 20000
            EXPECT_EQ(c20k.MinRttUs(), 20000LL);
            EXPECT_EQ(c20k.EpsilonUs(), 4000LL);
        }

        // 统一时间轴映射：异构固定 Mac 为基准轴；同构固定小写 hostId 字典序小者为基准轴
        {
            PeerProtocol::PeerClockSync winClk;
            // T_mac - T_win = +500,000
            EXPECT_TRUE(winClk.RecordPong(1'000'000, 1'500'200, 1'500'210, 1'000'410));
            EXPECT_EQ(winClk.PeerMinusLocalOffsetUs(), 500'000LL);
            // Windows -> unified (Mac axis): local + offset
            EXPECT_EQ(winClk.LocalToUnifiedUs(1'000'000, "windows", "macos", "0000-win", "ffff-mac"), 1'500'000LL);
            // Mac -> unified (Mac axis): offset == 0
            EXPECT_EQ(winClk.LocalToUnifiedUs(1'500'000, "macos", "windows", "ffff-mac", "0000-win"), 1'500'000LL);
            // 同构配对：小写字典序较小 hostId 为基准轴
            EXPECT_EQ(winClk.LocalToUnifiedUs(1'000'000, "windows", "windows", "aaaa-host", "BBBB-host"), 1'000'000LL);
            EXPECT_EQ(winClk.LocalToUnifiedUs(1'000'000, "windows", "windows", "BBBB-host", "aaaa-host"), 1'500'000LL);
        }

        // 单调时钟非负且单调非减
        int64_t const m1 = PeerProtocol::MonotonicNowUs();
        int64_t const m2 = PeerProtocol::MonotonicNowUs();
        EXPECT_TRUE(m2 >= m1);
    }

    // 61. Symmetric KVM v2 (§2.3 & §8.3.3): UnifiedEventPrecedence Mac-First、同构小 hostId 与 500 组随机序列严格全序
    void TestSymmetricV2UnifiedEventPrecedenceAndStrictTotalOrder()
    {
        using P = SoftKvm::UnifiedEventPrecedence;
        int64_t const eps = 300LL;

        // 异构 Mac <-> Win：|t_Mac - t_Win| == 0, +ε, -ε 均 100% 判定 Mac 在前
        EXPECT_EQ(P::Compare(1000, "macos", "z-mac", 1, 1000, "windows", "a-win", 1, eps), P::Order::Before);
        EXPECT_EQ(P::Compare(1000 + eps, "macos", "z-mac", 1, 1000, "windows", "a-win", 1, eps), P::Order::Before);
        EXPECT_EQ(P::Compare(1000 - eps, "macos", "z-mac", 1, 1000, "windows", "a-win", 1, eps), P::Order::Before);
        EXPECT_EQ(P::Compare(1000, "windows", "a-win", 1, 1000 + eps, "macos", "z-mac", 1, eps), P::Order::After);

        // Win 早于 Mac 超过 ε (t_Win = t_Mac - (ε + 1)) -> 严格判定 Win 在前
        EXPECT_EQ(P::Compare(1000 - (eps + 1), "windows", "a-win", 1, 1000, "macos", "z-mac", 1, eps), P::Order::Before);
        EXPECT_EQ(P::Compare(1000, "macos", "z-mac", 1, 1000 - (eps + 1), "windows", "a-win", 1, eps), P::Order::After);

        // 同构 Mac <-> Mac 与 Win <-> Win：<= ε 内按归一化小写 hostId 字典序决胜
        EXPECT_EQ(P::Compare(1000 + eps, "macos", "AAAA-1", 1, 1000, "macos", "bbbb-2", 1, eps), P::Order::Before);
        EXPECT_EQ(P::Compare(1000 + eps, "windows", "a-win", 1, 1000, "windows", "B-win", 1, eps), P::Order::Before);
        EXPECT_EQ(P::Compare(1000 - (eps + 1), "windows", "B-win", 1, 1000, "windows", "a-win", 1, eps), P::Order::Before);

        // 同源严格按 seq 保序（忽略 ε）
        EXPECT_EQ(P::Compare(5000, "windows", "a-win", 1, 1000, "windows", "a-win", 2, eps), P::Order::Before);
        EXPECT_EQ(P::Compare(1000, "macos", "z-mac", 10, 1000, "macos", "z-mac", 5, eps), P::Order::After);

        // 500 组随机序列：验证 SortKey 三元组与 pairwise Compare 等价、严格弱序（非自反、反对称、传递）且 100% 保持单源 seq 递增
        std::mt19937_64 rng(0xC06E2026ULL);
        for (int trial = 0; trial < 500; ++trial)
        {
            int64_t const trialEps = static_cast<int64_t>(250 + (rng() % 3751));
            struct Item
            {
                bool isMac{ false };
                int64_t ts{ 0 };
                uint32_t seq{ 0 };
                P::SortKey key{};
            };
            std::vector<Item> items;
            int64_t macClock = 10'000;
            int64_t winClock = 10'000;
            uint32_t macSeq = 0;
            uint32_t winSeq = 0;
            size_t const n = 16u + static_cast<size_t>(rng() % 17u);
            items.reserve(n);
            for (size_t i = 0; i < n; ++i)
            {
                bool const isMac = (rng() & 1u) != 0u;
                int64_t const step = static_cast<int64_t>(rng() % 800);
                if (isMac)
                {
                    macClock += step;
                    ++macSeq;
                    items.push_back(Item{ true, macClock, macSeq, P::MakeSortKey(macClock, true, macSeq, trialEps) });
                }
                else
                {
                    winClock += step;
                    ++winSeq;
                    items.push_back(Item{ false, winClock, winSeq, P::MakeSortKey(winClock, false, winSeq, trialEps) });
                }
            }

            // 验证 pairwise Compare 与 SortKey 在所有异源对上 100% 等价 + 反对称
            for (size_t i = 0; i < items.size(); ++i)
            {
                EXPECT_TRUE(!(items[i].key < items[i].key)); // 非自反
                for (size_t j = 0; j < items.size(); ++j)
                {
                    if (i == j) continue;
                    bool const keyLt = items[i].key < items[j].key;
                    bool const revLt = items[j].key < items[i].key;
                    EXPECT_TRUE(!(keyLt && revLt)); // 反对称
                    if (items[i].isMac != items[j].isMac)
                    {
                        auto const cmp = P::Compare(
                            items[i].ts, items[i].isMac ? "macos" : "windows", items[i].isMac ? "mac-1" : "win-1", items[i].seq,
                            items[j].ts, items[j].isMac ? "macos" : "windows", items[j].isMac ? "mac-1" : "win-1", items[j].seq,
                            trialEps);
                        EXPECT_EQ(keyLt, cmp == P::Order::Before);
                    }
                }
            }

            std::shuffle(items.begin(), items.end(), rng);
            std::sort(items.begin(), items.end(), [](Item const& a, Item const& b) {
                return a.key < b.key;
            });

            // 排序后校验传递有序且双源内部 seq 严格递增
            uint32_t lastMacSeq = 0;
            uint32_t lastWinSeq = 0;
            for (size_t i = 0; i < items.size(); ++i)
            {
                if (i > 0)
                {
                    EXPECT_TRUE(items[i - 1u].key < items[i].key);
                }
                if (items[i].isMac)
                {
                    EXPECT_TRUE(items[i].seq > lastMacSeq);
                    lastMacSeq = items[i].seq;
                }
                else
                {
                    EXPECT_TRUE(items[i].seq > lastWinSeq);
                    lastWinSeq = items[i].seq;
                }
            }
        }
    }

    // 62. Symmetric KVM v2 (§3.1 & §8.3.4): MotionLeaseArbiter 0ms 获锁、飞行 RTT 抢占、150ms 互斥与拖拽永不过期
    void TestRustLeaseReconciliation()
    {
        SoftKvm::MotionLeaseArbiter lease;
        lease.InheritLease("win", "windows", 1000, 1000, 3);
        EXPECT_EQ(lease.ApplyRemoteLeaseSync("WIN", "windows", 1000, 1200, 1000, 6000), 0);
        EXPECT_EQ(lease.HolderButtonsMask(), 3);
        EXPECT_EQ(lease.ApplyRemoteLeaseSync("mac", "macos", 1100, 1300, 1000, 6000), 3);
        EXPECT_EQ(lease.HolderHostId(), std::string("mac"));
        EXPECT_EQ(lease.ApplyRemoteLeaseSync("win", "windows", 500, 9000, 1000, 6000), 0);
        EXPECT_EQ(lease.HolderHostId(), std::string("mac"));
    }

    void TestSymmetricV2MotionLeaseArbiterPreemptionAndDragHold()
    {
        SoftKvm::MotionLeaseArbiter arb;
        int64_t const eps = 300LL;
        int64_t const raceWin = SoftKvm::MotionLeaseArbiter::ComputeRaceWindowUs(2'000LL); // 6,000 us
        EXPECT_EQ(raceWin, 6'000LL);

        // 非物理动作绝不获取空闲租约
        auto nonPhys = arb.TryAcquireOrContinue("win-1", "windows", "mac-1", "macos", 1000, 1000, 0u, false, eps, raceWin);
        EXPECT_EQ(nonPhys.action, SoftKvm::MotionLeaseAction::IgnoreNonPhysical);
        EXPECT_TRUE(!arb.ActiveHolder(1000).has_value());

        // 1) 静止态 Win 鼠 0ms 乐观获锁（并乐观按下左键 mask = 0x01）
        auto d1 = arb.TryAcquireOrContinue("win-1", "windows", "mac-1", "macos", 1000, 1000, 0x01u, true, eps, raceWin);
        EXPECT_EQ(d1.action, SoftKvm::MotionLeaseAction::AcquireNew);
        EXPECT_TRUE(d1.Allowed());
        EXPECT_TRUE(d1.shouldBroadcastLeaseSync);
        EXPECT_EQ(arb.HolderHostId(), std::string("win-1"));

        // 2) 2ms 后（仍在 6ms 飞行 RTT 抢占窗内）收到 Mac 鼠起动包 (t_Mac = 1150, |1150-1000| = 150 <= 300 = ε)
        //    -> Mac 鼠无感抢占租约，并返回 Win 需清理的乐观按键掩码 0x01！
        auto dPreempt = arb.TryAcquireOrContinue("mac-1", "macos", "win-1", "windows", 1150, 3000, 0x00u, true, eps, raceWin);
        EXPECT_EQ(dPreempt.action, SoftKvm::MotionLeaseAction::PreemptPrevious);
        EXPECT_TRUE(dPreempt.Allowed());
        EXPECT_EQ(dPreempt.preemptedHolderHostId, std::string("win-1"));
        EXPECT_EQ(dPreempt.buttonsToReleaseOnPreempt, 0x01u);
        EXPECT_EQ(arb.HolderHostId(), std::string("mac-1"));

        // 3) 持锁鼠间隔 100ms (< 150ms) 持续移动期间，另一只鼠 100% 返回 SwallowIgnore
        auto dCont = arb.TryAcquireOrContinue("mac-1", "macos", "win-1", "windows", 103'000, 103'000, 0x00u, true, eps, raceWin);
        EXPECT_EQ(dCont.action, SoftKvm::MotionLeaseAction::AllowContinue);
        auto dWinBlocked = arb.TryAcquireOrContinue("win-1", "windows", "mac-1", "macos", 200'000, 200'000, 0x00u, true, eps, raceWin);
        EXPECT_EQ(dWinBlocked.action, SoftKvm::MotionLeaseAction::SwallowIgnore);
        EXPECT_TRUE(!dWinBlocked.Allowed());

        // 4) 持锁鼠按住左键拖拽并静止停顿 2000ms (> 150ms)：因 holderButtonsMask != 0 租约绝不到期！
        auto dDragStart = arb.TryAcquireOrContinue("mac-1", "macos", "win-1", "windows", 210'000, 210'000, 0x01u, true, eps, raceWin);
        EXPECT_EQ(dDragStart.action, SoftKvm::MotionLeaseAction::AllowContinue);
        EXPECT_TRUE(!arb.IsIdleAt(2'210'000));
        auto dWinDuringDrag = arb.TryAcquireOrContinue("win-1", "windows", "mac-1", "macos", 2'210'000, 2'210'000, 0x00u, true, eps, raceWin);
        EXPECT_EQ(dWinDuringDrag.action, SoftKvm::MotionLeaseAction::SwallowIgnore);

        // 5) 松开左键后 < 150ms 仍互斥，满 150ms 后 Win 鼠首帧 0ms 无缝接棒！
        auto dDragRelease = arb.TryAcquireOrContinue("mac-1", "macos", "win-1", "windows", 2'220'000, 2'220'000, 0x00u, false, eps, raceWin);
        EXPECT_EQ(dDragRelease.action, SoftKvm::MotionLeaseAction::AllowContinue);
        EXPECT_TRUE(!arb.IsIdleAt(2'369'999));
        auto dTooSoon = arb.TryAcquireOrContinue("win-1", "windows", "mac-1", "macos", 2'369'999, 2'369'999, 0x00u, true, eps, raceWin);
        EXPECT_EQ(dTooSoon.action, SoftKvm::MotionLeaseAction::SwallowIgnore);

        EXPECT_TRUE(arb.IsIdleAt(2'370'000));
        auto dHandoff = arb.TryAcquireOrContinue("win-1", "windows", "mac-1", "macos", 2'370'000, 2'370'000, 0x00u, true, eps, raceWin);
        EXPECT_EQ(dHandoff.action, SoftKvm::MotionLeaseAction::AcquireNew);
        EXPECT_EQ(arb.HolderHostId(), std::string("win-1"));

        // 6) 跨缝租约继承 InheritLease 保留按住拖拽键不断流
        SoftKvm::MotionLeaseArbiter peerArb;
        peerArb.InheritLease("win-1", "windows", 2'370'000, 2'375'000, 0x01u);
        EXPECT_TRUE(peerArb.IsHeldBy("win-1", 5'000'000));
        EXPECT_TRUE(peerArb.IsHeldByOther("mac-1", 5'000'000));
        peerArb.Reset();
        EXPECT_TRUE(peerArb.IsIdleAt(5'000'000));
    }

    // 63. Symmetric KVM v2 (§4.2, §4.4 & §8.3.5): UnifiedKeyMergeQueue + PerSourceKeyTracker 双盘定序与修饰键并集
    void TestSymmetricV2KeyMergeQueueAndPerSourceKeyTracker()
    {
        // 1) Δ_hold 公式边界验证：400us -> 2000us, 3000us -> 3000us, 30000us -> 8000us
        EXPECT_EQ(SoftKvm::UnifiedKeyMergeQueue::ComputeHoldWindowUs(400LL), 2'000LL);
        EXPECT_EQ(SoftKvm::UnifiedKeyMergeQueue::ComputeHoldWindowUs(3'000LL), 3'000LL);
        EXPECT_EQ(SoftKvm::UnifiedKeyMergeQueue::ComputeHoldWindowUs(30'000LL), 8'000LL);

        SoftKvm::UnifiedKeyMergeQueue q;
        int64_t const eps = 300LL;
        int64_t const minRtt = 3'000LL; // Δ_hold = 3,000 us

        // 2) 单盘 >500ms 独立输入 -> 0ms 直通（队列保持为空）
        auto fp1 = q.Push(SoftKvm::KeySource::Local, 0x0004u, true, false, 1'000'000, 1'000'000, 1u, false, eps, minRtt);
        EXPECT_TRUE(fp1.passedThroughImmediately);
        EXPECT_EQ(fp1.readyToEmit.size(), 1u);
        EXPECT_TRUE(q.Empty());

        // 600ms 后远端单独打字 -> 对立源已超时 >500ms，同样 0ms 直通！
        auto fp2 = q.Push(SoftKvm::KeySource::Remote, 0x0005u, true, false, 1'600'000, 1'600'000, 1u, true, eps, minRtt);
        EXPECT_TRUE(fp2.passedThroughImmediately);
        EXPECT_EQ(fp2.readyToEmit.size(), 1u);
        EXPECT_TRUE(q.Empty());

        // 3) 双盘 500ms 内共现并发敲击：
        //    本地 Win 先到达队列 (t_Win = 1,700,000, isPriority=false)，
        //    随后 500us 远端 Mac 到达 (t_Mac = 1,700,200, 落在 ε=300 内 -> Mac 优先！)
        auto co1 = q.Push(SoftKvm::KeySource::Local, 0x001Au /*'w'*/, true, false, 1'700'000, 1'700'000, 2u, false, eps, minRtt);
        EXPECT_TRUE(!co1.passedThroughImmediately);
        EXPECT_TRUE(co1.readyToEmit.empty());
        EXPECT_EQ(q.Size(), 1u);

        auto co2 = q.Push(SoftKvm::KeySource::Remote, 0x0010u /*'m'*/, true, false, 1'700'200, 1'700'500, 2u, true, eps, minRtt);
        EXPECT_TRUE(!co2.passedThroughImmediately);
        // Mac (effectiveTs = 1,699,900) < Win watermark (1,700,000) -> Early Watermark Flush 零等待立刻先吐出 Mac 'm'！
        EXPECT_EQ(co2.readyToEmit.size(), 1u);
        EXPECT_EQ(co2.readyToEmit[0].hidUsage, 0x0010u);
        EXPECT_EQ(q.Size(), 1u); // Win 'w' 仍在队列等待 Δ_hold 或 Mac 水位超越

        // 再收到 Mac 下一个更晚按键 (t_Mac = 1,701,000 -> effectiveTs = 1,700,700 > Win 1,700,000) -> 立刻冲刷 Win 'w'！
        auto co3 = q.Push(SoftKvm::KeySource::Remote, 0x0011u /*'n'*/, true, false, 1'701'000, 1'701'100, 3u, true, eps, minRtt);
        EXPECT_EQ(co3.readyToEmit.size(), 1u);
        EXPECT_EQ(co3.readyToEmit[0].hidUsage, 0x001Au); // Win 'w' 按水位超越立刻出队
        EXPECT_EQ(q.Size(), 1u); // Mac 'n' 仍在队列

        // Δ_hold = 3000us 到期后冲刷最后一条 Mac 'n'
        EXPECT_TRUE(q.DrainReady(1'704'099, minRtt).empty());
        auto flushed = q.DrainReady(1'704'100, minRtt);
        EXPECT_EQ(flushed.size(), 1u);
        EXPECT_EQ(flushed[0].hidUsage, 0x0011u);
        EXPECT_TRUE(q.Empty());

        // 4) 64 槽容量安全阀：连续灌入 65 条双盘事件不溢出且自动冲刷最老项
        for (uint32_t i = 0; i < 65u; ++i)
        {
            (void)q.Push(SoftKvm::KeySource::Local, static_cast<uint16_t>(0x04u + (i % 20u)), true, false,
                1'710'000 + static_cast<int64_t>(i) * 10LL, 1'710'000 + static_cast<int64_t>(i) * 10LL,
                100u + i, false, eps, minRtt);
        }
        EXPECT_TRUE(q.Size() <= SoftKvm::UnifiedKeyMergeQueue::kMaxQueueDepth);
        EXPECT_TRUE(!q.DrainAll().empty());

        // 5) PerSourceKeyTracker：跨盘修饰键 OR-Gate 并集与分源/全量 KeyUpSweep
        SoftKvm::PerSourceKeyTracker kt;
        // 盘 A (Local) 按住 LeftShift (0xE1) -> 注入一次 ModifierDown
        auto sA1 = kt.OnKey(SoftKvm::KeySource::Local, 0x00E1u, true);
        EXPECT_TRUE(sA1.shouldInjectToOs && sA1.injectDown);
        EXPECT_EQ(sA1.effectiveModifiersMask, static_cast<uint8_t>(1u << 1));

        // 盘 B (Remote) 敲 'a' (0x04) -> EffectiveModifiersMask 必含 LeftShift！
        auto bA = kt.OnKey(SoftKvm::KeySource::Remote, 0x0004u, true);
        EXPECT_TRUE(bA.shouldInjectToOs && bA.injectDown);
        EXPECT_EQ(bA.effectiveModifiersMask, static_cast<uint8_t>(1u << 1));

        // 盘 B 也按住 LeftShift -> OS 已有 Shift Down，绝不发重复 ModifierDown
        auto sB1 = kt.OnKey(SoftKvm::KeySource::Remote, 0x00E1u, true);
        EXPECT_TRUE(!sB1.shouldInjectToOs);

        // 盘 A 先松开 LeftShift -> 盘 B 仍按住，绝不发出 OS Shift Up！
        auto sAUp = kt.OnKey(SoftKvm::KeySource::Local, 0x00E1u, false);
        EXPECT_TRUE(!sAUp.shouldInjectToOs);
        EXPECT_TRUE(kt.IsInjectedInOs(0x00E1u));
        EXPECT_EQ(kt.EffectiveModifiersMask(), static_cast<uint8_t>(1u << 1));

        // 盘 B 也松开 LeftShift -> 此时才发出唯一一次 OS Shift Up！
        auto sBUp = kt.OnKey(SoftKvm::KeySource::Remote, 0x00E1u, false);
        EXPECT_TRUE(sBUp.shouldInjectToOs && !sBUp.injectDown);
        EXPECT_TRUE(!kt.IsInjectedInOs(0x00E1u));
        EXPECT_EQ(kt.EffectiveModifiersMask(), 0u);

        // 分源 SweepSource(Remote)：保留 Local 正按住的键，仅释放仅由 Remote 按住的键
        kt.OnKey(SoftKvm::KeySource::Local, 0x00E0u, true);  // Local LCtrl
        kt.OnKey(SoftKvm::KeySource::Remote, 0x00E0u, true); // Remote LCtrl (overlap)
        kt.OnKey(SoftKvm::KeySource::Remote, 0x0006u, true); // Remote 'c' (remote-only)
        auto remoteSwept = kt.SweepSource(SoftKvm::KeySource::Remote);
        // 'a' (0x04) 和 'c' (0x06) 必须被释放，但 LCtrl (0xE0) 仍由 Local 按住，绝不释放！
        EXPECT_EQ(remoteSwept.size(), 2u);
        EXPECT_TRUE(kt.IsHeld(SoftKvm::KeySource::Local, 0x00E0u));
        EXPECT_TRUE(kt.IsInjectedInOs(0x00E0u));

        // 全量 SweepAll 释放剩余所有键并清空位图
        auto allSwept = kt.SweepAll();
        EXPECT_EQ(allSwept.size(), 1u);
        EXPECT_EQ(allSwept[0], 0x00E0u);
        EXPECT_TRUE(!kt.HasAnyHeld());
    }

    // 64. Symmetric KVM v2 (§1.4, §6.1, §6.2 & §8.3.6): 对称合体、LWW 同按决胜、同跨 0x30 Glare 消解、校准驱动端与四象限 0x2B 路由
    void TestSymmetricV2PooledLwwGlareAndFourQuadrantDragRouting()
    {
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-1"; macDisp.isActive = true;
        macDisp.boundsX = 0; macDisp.boundsY = 0; macDisp.boundsW = 2560; macDisp.boundsH = 1440;
        macDisp.orientedWidthMm = 597.0; macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-1"; winDisp.isActive = true;
        winDisp.boundsX = 0; winDisp.boundsY = 0; winDisp.boundsW = 1920; winDisp.boundsH = 1080;
        winDisp.orientedWidthMm = 597.0; winDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-uuid"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1; macTopo.displays = { macDisp };
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-uuid"; winTopo.os = "windows"; winTopo.activeDisplayCount = 1; winTopo.displays = { winDisp };

        auto layout = PeerLayout::MakeDefaultLayout("mac-uuid", macDisp, "win-uuid", winDisp, 1000);

        SoftKvm::SoftKvmStateMachine macSm;
        SoftKvm::SoftKvmStateMachine winSm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        macSm.Configure(cfg, "mac-uuid", "macos");
        winSm.Configure(cfg, "win-uuid", "windows");
        macSm.UpdateContext(true, macTopo, winTopo, layout);
        winSm.UpdateContext(true, winTopo, macTopo, layout);

        // 1) 同毫秒双端同时按 Toggle ON -> LWW 冲突收敛至 Mac 为唯一焦点（Mac 留 PooledLocalFocus，Win 切 PooledRemoteFocus 隐鼠！）
        auto macOn = macSm.ToggleCrossingMode(5000);
        auto winOn = winSm.ToggleCrossingMode(5000);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(macOn.sendControlSync.has_value() && winOn.sendControlSync.has_value());

        auto macRecvWin = macSm.OnRemoteControlSync(*winOn.sendControlSync, 5001);
        auto winRecvMac = winSm.OnRemoteControlSync(*macOn.sendControlSync, 5001);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_EQ(macSm.ActiveFocusHostId(), std::string("mac-uuid"));
        EXPECT_TRUE(!macRecvWin.hideAndParkLocalCursor.has_value());

        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_EQ(winSm.ActiveFocusHostId(), std::string("mac-uuid"));
        EXPECT_TRUE(winRecvMac.hideAndParkLocalCursor.value_or(false));

        // 2) 同毫秒双端同时发出 0x30 KvmCrossEnter（Glare 碰撞）：
        //    场景 A：|t_Mac - t_Win| <= ε -> Mac 优先，绝不出现双端同时 PooledRemoteFocus（零双隐光标死锁）！
        macSm.Reset();
        winSm.Reset();
        macSm.ToggleCrossingMode(6000); // Mac PooledLocalFocus (sid=1)
        winSm.ToggleCrossingMode(6000); // Win PooledLocalFocus (sid=1)
        auto macCross = macSm.OnLocalCursorAt(2559.0, 720.0, 10, 0, 6100, 6100, false, 6'100'200LL, "mac-uuid", 0u);
        auto winCross = winSm.OnLocalCursorAt(0.0, 540.0, -10, 0, 6100, 6100, false, 6'100'000LL, "win-uuid", 0u);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_TRUE(macCross.sendCrossEnter.has_value() && winCross.sendCrossEnter.has_value());

        // 互收对方 0x30（ε = 300us，|6100200 - 6100000| = 200 <= 300 -> Mac 跨出有效 -> Mac 保持 RemoteFocus，Win 撤回进 LocalFocus！）
        auto macGlare = macSm.OnRemoteCrossEnter(*winCross.sendCrossEnter, 6105, 300LL);
        auto winGlare = winSm.OnRemoteCrossEnter(*macCross.sendCrossEnter, 6105, 300LL);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(!macGlare.warpLocalCursor.has_value());
        EXPECT_TRUE(winGlare.warpLocalCursor.has_value());
        EXPECT_TRUE(winGlare.hideAndParkLocalCursor.has_value() && !(*winGlare.hideAndParkLocalCursor));

        //    场景 B：Win 严格早于 Mac 超过 ε (t_Win = 7'000'000, t_Mac = 7'000'500, ε = 300) -> Win 跨出胜出，Mac 撤回进 LocalFocus！
        macSm.Reset();
        winSm.Reset();
        macSm.ToggleCrossingMode(7000);
        winSm.ToggleCrossingMode(7000);
        auto macCrossLate = macSm.OnLocalCursorAt(2559.0, 720.0, 10, 0, 7100, 7100, false, 7'000'500LL, "mac-uuid", 0u);
        auto winCrossEarly = winSm.OnLocalCursorAt(0.0, 540.0, -10, 0, 7100, 7100, false, 7'000'000LL, "win-uuid", 0u);
        (void)macSm.OnRemoteCrossEnter(*winCrossEarly.sendCrossEnter, 7105, 300LL);
        (void)winSm.OnRemoteCrossEnter(*macCrossLate.sendCrossEnter, 7105, 300LL);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledLocalFocus);

        // 3) 实屏校准驱动端去角色化解析（§6.2.4）
        EXPECT_EQ(SoftKvm::ResolveCalibrationActiveDriverHostId(SoftKvm::PoolMode::PooledOpen, "win-uuid", "mac-uuid", "mac-uuid"), std::string("win-uuid"));
        EXPECT_EQ(SoftKvm::ResolveCalibrationActiveDriverHostId(SoftKvm::PoolMode::PooledOpen, "", "mac-uuid", "win-uuid"), std::string("mac-uuid"));
        EXPECT_EQ(SoftKvm::ResolveCalibrationActiveDriverHostId(SoftKvm::PoolMode::Locked, "win-uuid", "mac-uuid", "mac-uuid"), std::string("mac-uuid"));

        // 4) 2×2 四象限 0x2B 双向文件拖拽路由谓词验证（§6.1.1 & §8.3.6）
        //    Q1: Mac 鼠 Mac -> Win（Win 收到 0x2B(enter)，Win 物理左键未在远端按住 -> false -> 正向 ClipboardAndFileSync）
        EXPECT_TRUE(!SoftKvm::ShouldRouteIncomingDragToReverseInbound(SoftKvm::KvmState::PooledLocalFocus, false, 1000, 900));
        //    Q2: Win 鼠 Win -> Mac（Mac 收到 0x2B(enter)，Mac 物理左键未在远端按住 -> false -> 正向 ClipboardSyncController）
        EXPECT_TRUE(!SoftKvm::ShouldRouteIncomingDragToReverseInbound(SoftKvm::KvmState::PooledLocalFocus, false, 1000, 900));
        //    Q3: Mac 鼠 Win -> Mac（Mac 物理左键在远端按住，收到 0x2B 时仍 PooledRemoteFocus 或刚返焦点 <=500ms -> true -> ReverseInboundDrag）
        EXPECT_TRUE(SoftKvm::ShouldRouteIncomingDragToReverseInbound(SoftKvm::KvmState::PooledRemoteFocus, true, 1000, 0));
        EXPECT_TRUE(SoftKvm::ShouldRouteIncomingDragToReverseInbound(SoftKvm::KvmState::PooledLocalFocus, true, 1400, 1000));
        //    Q4: Win 鼠 Mac -> Win（Win 物理左键在远端按住，返焦点超时 >500ms 不再误判反向拖拽）
        EXPECT_TRUE(SoftKvm::ShouldRouteIncomingDragToReverseInbound(SoftKvm::KvmState::PooledLocalFocus, true, 1500, 1000));
        EXPECT_TRUE(!SoftKvm::ShouldRouteIncomingDragToReverseInbound(SoftKvm::KvmState::PooledLocalFocus, true, 1501, 1000));
    }

    // 65. P0 回归：Win 跨出至 Mac 后顺序返程（+460ms/+920ms/+104,000ms 及 Mac/Win 双鼠路径）绝不被 Glare 误丢
    void TestP0SequentialReturnAfterWinOutboundCrossNeverGlareDropped()
    {
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-1"; macDisp.isActive = true;
        macDisp.boundsX = 0; macDisp.boundsY = 0; macDisp.boundsW = 2560; macDisp.boundsH = 1440;
        macDisp.orientedWidthMm = 597.0; macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-1"; winDisp.isActive = true;
        winDisp.boundsX = 0; winDisp.boundsY = 0; winDisp.boundsW = 1920; winDisp.boundsH = 1080;
        winDisp.orientedWidthMm = 597.0; winDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-uuid"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1; macTopo.displays = { macDisp };
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-uuid"; winTopo.os = "windows"; winTopo.activeDisplayCount = 1; winTopo.displays = { winDisp };

        auto layout = PeerLayout::MakeDefaultLayout("mac-uuid", macDisp, "win-uuid", winDisp, 1000);

        SoftKvm::SoftKvmStateMachine winSm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        winSm.Configure(cfg, "win-uuid", "windows");
        winSm.UpdateContext(true, winTopo, macTopo, layout);

        // 路径 A：Mac 鼠路径（0x34(#2) -> 0x30(#3) -> Win->Mac 0x30(#4) -> +460ms/+920ms/+104,000ms Mac->Win 0x30(#4/#5)）
        auto sync2 = SoftKvm::MakeCrossingModeSyncMessage(
            2u, true, false, 10'000, "toggle_on",
            PeerProtocol::kKvmSymmetricProtocolVersion,
            "mac-uuid", "mac-uuid", "mac-uuid");
        (void)winSm.OnRemoteControlSync(sync2, 10'000);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_EQ(winSm.ActiveSessionId(), 2u);

        SoftKvm::KvmCrossEnterMessage macEnter3{};
        macEnter3.sessionId = 3u;
        macEnter3.fromHostId = "mac-uuid";
        macEnter3.targetDisplayKey = "win-1";
        macEnter3.entryX = 6.0;
        macEnter3.entryY = 540.0;
        macEnter3.tsMs = 10'100;
        macEnter3.unifiedTsUs = 10'100'000LL;
        auto fx3 = winSm.OnRemoteCrossEnter(macEnter3, 10'100, 300LL);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_EQ(winSm.ActiveSessionId(), 3u);
        EXPECT_TRUE(!fx3.glareRejectedRemoteEnter);

        // 依次模拟 3 轮：+460ms 收到同号 #4、+920ms 收到 #5、+104,000ms 收到较低历史号 #5
        uint64_t const delaysMs[3] = { 460ULL, 920ULL, 104'000ULL };
        uint32_t const peerReturnSids[3] = { 4u, 5u, 5u };
        uint64_t nowMs = 10'500ULL;
        for (int round = 0; round < 3; ++round)
        {
            // 先内移解除防反弹，再推左缝跨回 Mac
            (void)winSm.OnLocalCursorAt(40.0, 540.0, 20, 0, static_cast<int64_t>(nowMs), nowMs);
            nowMs += 50ULL;
            int64_t const outUnifiedUs = static_cast<int64_t>(nowMs) * 1000LL;
            uint32_t const sidBeforeCross = winSm.ActiveSessionId();
            auto winOut = winSm.OnLocalCursorAt(0.0, 540.0, -10, 0, static_cast<int64_t>(nowMs), nowMs, false, outUnifiedUs, "mac-uuid", 0u);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_TRUE(winOut.sendCrossEnter.has_value());
            EXPECT_TRUE(winOut.sendCrossEnter->prevSessionId.has_value());
            EXPECT_EQ(*winOut.sendCrossEnter->prevSessionId, sidBeforeCross);

            nowMs += delaysMs[round];
            SoftKvm::KvmCrossEnterMessage macBack{};
            macBack.sessionId = peerReturnSids[round];
            macBack.fromHostId = "mac-uuid";
            macBack.targetDisplayKey = "win-1";
            macBack.entryX = 6.0;
            macBack.entryY = 540.0;
            macBack.tsMs = static_cast<int64_t>(nowMs);
            macBack.unifiedTsUs = static_cast<int64_t>(nowMs) * 1000LL;

            auto retFx = winSm.OnRemoteCrossEnter(macBack, nowMs, 300LL);
            EXPECT_TRUE(!retFx.glareRejectedRemoteEnter);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_TRUE(retFx.hideAndParkLocalCursor.has_value() && !(*retFx.hideAndParkLocalCursor));
            EXPECT_TRUE(retFx.setLocalCursorLocked.has_value() && !(*retFx.setLocalCursorLocked));
            EXPECT_TRUE(retFx.warpLocalCursor.has_value());
        }

        // 路径 B：Win 鼠路径（0x34(#8) -> Win->Mac 0x30(#9) -> >25ms 后 Mac->Win 0x30(#8/#10)）
        winSm.Reset();
        auto sync8 = SoftKvm::MakeCrossingModeSyncMessage(
            8u, true, false, 200'000, "toggle_on",
            PeerProtocol::kKvmSymmetricProtocolVersion,
            "win-uuid", "win-uuid", "win-uuid");
        (void)winSm.OnRemoteControlSync(sync8, 200'000);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_EQ(winSm.ActiveSessionId(), 8u);

        uint32_t const winPathReturnSids[2] = { 8u, 10u };
        uint64_t const winPathDelaysMs[2] = { 30ULL, 500ULL };
        uint64_t tWin = 200'200ULL;
        for (int i = 0; i < 2; ++i)
        {
            (void)winSm.OnLocalCursorAt(40.0, 540.0, 20, 0, static_cast<int64_t>(tWin), tWin);
            tWin += 40ULL;
            auto winOut = winSm.OnLocalCursorAt(0.0, 540.0, -10, 0, static_cast<int64_t>(tWin), tWin, false, static_cast<int64_t>(tWin) * 1000LL, "win-uuid", 0u);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_TRUE(winOut.sendCrossEnter.has_value());
            if (i == 0)
            {
                EXPECT_EQ(winOut.sendCrossEnter->sessionId, 9u);
            }

            tWin += winPathDelaysMs[i]; // 均 > 25ms
            SoftKvm::KvmCrossEnterMessage macBack{};
            macBack.sessionId = winPathReturnSids[i];
            macBack.fromHostId = "mac-uuid";
            macBack.targetDisplayKey = "win-1";
            macBack.entryX = 6.0;
            macBack.entryY = 540.0;
            macBack.tsMs = static_cast<int64_t>(tWin);
            macBack.unifiedTsUs = static_cast<int64_t>(tWin) * 1000LL;

            auto retFx = winSm.OnRemoteCrossEnter(macBack, tWin, 300LL);
            EXPECT_TRUE(!retFx.glareRejectedRemoteEnter);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_TRUE(retFx.hideAndParkLocalCursor.has_value() && !(*retFx.hideAndParkLocalCursor));
            EXPECT_TRUE(retFx.warpLocalCursor.has_value());
        }
    }

    // 66. P0 回归：Glare 异时钟域安全（缺 unifiedTsUs + 快墙钟不误丢）、S_Mac<S_Win 真碰撞对称收敛、双缝<25ms 因果返程豁免及 prevSessionId JSON 编解码
    void TestP0GlareClockDomainSafetyAndAsymmetricSidConvergence()
    {
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-1"; macDisp.isActive = true;
        macDisp.boundsX = 0; macDisp.boundsY = 0; macDisp.boundsW = 2560; macDisp.boundsH = 1440;
        macDisp.orientedWidthMm = 597.0; macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-1"; winDisp.isActive = true;
        winDisp.boundsX = 0; winDisp.boundsY = 0; winDisp.boundsW = 1920; winDisp.boundsH = 1080;
        winDisp.orientedWidthMm = 597.0; winDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-uuid"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1; macTopo.displays = { macDisp };
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-uuid"; winTopo.os = "windows"; winTopo.activeDisplayCount = 1; winTopo.displays = { winDisp };

        auto layout = PeerLayout::MakeDefaultLayout("mac-uuid", macDisp, "win-uuid", winDisp, 1000);

        SoftKvm::SoftKvmStateMachine macSm;
        SoftKvm::SoftKvmStateMachine winSm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        macSm.Configure(cfg, "mac-uuid", "macos");
        winSm.Configure(cfg, "win-uuid", "windows");
        macSm.UpdateContext(true, macTopo, winTopo, layout);
        winSm.UpdateContext(true, winTopo, macTopo, layout);

        // 1) 缺 unifiedTsUs 且对端墙钟快 +2000ms：严禁回退 wallClockMs * 1000 导致误丢包！
        (void)winSm.ToggleCrossingMode(10'000);
        auto winOutNoUnified = winSm.OnLocalCursorAt(0.0, 540.0, -10, 0, 10'050, 10'050, false, std::nullopt, "win-uuid", 0u);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_TRUE(winOutNoUnified.sendCrossEnter.has_value());
        EXPECT_TRUE(!winOutNoUnified.sendCrossEnter->unifiedTsUs.has_value());

        SoftKvm::KvmCrossEnterMessage fastWallPeer{};
        fastWallPeer.sessionId = 1u;
        fastWallPeer.fromHostId = "mac-uuid";
        fastWallPeer.targetDisplayKey = "win-1";
        fastWallPeer.entryX = 6.0;
        fastWallPeer.entryY = 540.0;
        fastWallPeer.tsMs = 12'050; // 对端墙钟快 +2000ms
        fastWallPeer.unifiedTsUs = std::nullopt;
        auto fxNoUnified = winSm.OnRemoteCrossEnter(fastWallPeer, 10'055, 300LL);
        EXPECT_TRUE(!fxNoUnified.glareRejectedRemoteEnter);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(fxNoUnified.hideAndParkLocalCursor.has_value() && !(*fxNoUnified.hideAndParkLocalCursor));
        EXPECT_TRUE(fxNoUnified.warpLocalCursor.has_value());

        // 单侧缺失 unifiedTsUs（本机有 unifiedTsUs、旧端缺失）同样绝不误杀
        (void)winSm.OnLocalCursorAt(40.0, 540.0, 20, 0, 10'100, 10'100);
        auto winOutWithUnified = winSm.OnLocalCursorAt(0.0, 540.0, -10, 0, 10'120, 10'120, false, 10'120'000LL, "win-uuid", 0u);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_TRUE(winOutWithUnified.sendCrossEnter.has_value() && winOutWithUnified.sendCrossEnter->unifiedTsUs.has_value());
        auto fxOneSideMissing = winSm.OnRemoteCrossEnter(fastWallPeer, 10'125, 300LL);
        EXPECT_TRUE(!fxOneSideMissing.glareRejectedRemoteEnter);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);

        // 2) 历史偏移 S_Mac = 5 < S_Win = 6 真同毫秒 Glare（Δt = 100us <= ε = 300us）双端 100% 对称收敛！
        macSm.Reset();
        winSm.Reset();
        // 同步基线至 sid=4，且 Win 经 LWW 淘汰的旧 epoch 0x34(sid=5) 推进高水位至 5（验证 AdvanceSessionWatermark 在早退前生效）
        auto baseMacSync = SoftKvm::MakeCrossingModeSyncMessage(
            4u, true, false, 20'000, "toggle_on",
            PeerProtocol::kKvmSymmetricProtocolVersion,
            "mac-uuid", "mac-uuid", "mac-uuid");
        auto baseWinSync = SoftKvm::MakeCrossingModeSyncMessage(
            4u, true, false, 20'000, "toggle_on",
            PeerProtocol::kKvmSymmetricProtocolVersion,
            "win-uuid", "win-uuid", "win-uuid");
        (void)macSm.OnRemoteControlSync(baseMacSync, 20'000);
        (void)winSm.OnRemoteControlSync(baseWinSync, 20'000);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        // 用更旧 epochMs=19'000 但更高 sessionId=5 触发 Win 的 LWW 早退，验证高水位仍推进至 5
        auto staleLwwWatermark = SoftKvm::MakeCrossingModeSyncMessage(
            5u, true, false, 19'000, "stale_lww",
            PeerProtocol::kKvmSymmetricProtocolVersion,
            "mac-uuid", "mac-uuid", "mac-uuid");
        (void)winSm.OnRemoteControlSync(staleLwwWatermark, 20'001);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_EQ(winSm.ActiveSessionId(), 4u);

        // 双端同时推缝：Mac 产出 S_Mac = 5 (t = 20'100'100us)，Win 产出 S_Win = 6 (t = 20'100'000us)
        auto macCross5 = macSm.OnLocalCursorAt(2559.0, 720.0, 10, 0, 20'100, 20'100, false, 20'100'100LL, "mac-uuid", 0u);
        auto winCross6 = winSm.OnLocalCursorAt(0.0, 540.0, -10, 0, 20'100, 20'100, false, 20'100'000LL, "win-uuid", 0u);
        EXPECT_TRUE(macCross5.sendCrossEnter.has_value() && winCross6.sendCrossEnter.has_value());
        EXPECT_EQ(macCross5.sendCrossEnter->sessionId, 5u);
        EXPECT_EQ(winCross6.sendCrossEnter->sessionId, 6u);
        EXPECT_EQ(macCross5.sendCrossEnter->prevSessionId.value_or(0u), 4u);
        EXPECT_EQ(winCross6.sendCrossEnter->prevSessionId.value_or(0u), 4u);

        // 互收对方 0x30（Δt = 100us <= ε = 300us -> Mac 优先：Mac 保持 PooledRemoteFocus 且标记 glareRejectedRemoteEnter，Win 撤回进 PooledLocalFocus！）
        auto macGlareFx = macSm.OnRemoteCrossEnter(*winCross6.sendCrossEnter, 20'105, 300LL);
        auto winGlareFx = winSm.OnRemoteCrossEnter(*macCross5.sendCrossEnter, 20'105, 300LL);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_TRUE(macGlareFx.glareRejectedRemoteEnter);
        EXPECT_TRUE(!macGlareFx.warpLocalCursor.has_value());
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(!winGlareFx.glareRejectedRemoteEnter);
        EXPECT_TRUE(winGlareFx.warpLocalCursor.has_value());
        EXPECT_TRUE(winGlareFx.hideAndParkLocalCursor.has_value() && !(*winGlareFx.hideAndParkLocalCursor));

        // 3) 双缝 < 25ms 因果快返（prevSessionId == activeSessionId）：即使时间差 <= 25ms 且本机时标更早也绝不被 Glare 误杀
        (void)winSm.OnLocalCursorAt(40.0, 540.0, 20, 0, 30'000, 30'000);
        auto winFastOut = winSm.OnLocalCursorAt(0.0, 540.0, -10, 0, 30'050, 30'050, false, 30'050'000LL, "win-uuid", 0u);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_TRUE(winFastOut.sendCrossEnter.has_value());
        uint32_t const outSid = winFastOut.sendCrossEnter->sessionId;

        SoftKvm::KvmCrossEnterMessage macCausalReturn{};
        macCausalReturn.sessionId = outSid + 1u;
        macCausalReturn.prevSessionId = outSid; // 因果链明确指向刚跨出的会话
        macCausalReturn.fromHostId = "mac-uuid";
        macCausalReturn.targetDisplayKey = "win-1";
        macCausalReturn.entryX = 6.0;
        macCausalReturn.entryY = 540.0;
        macCausalReturn.tsMs = 30'058;
        macCausalReturn.unifiedTsUs = 30'058'000LL; // 晚于 Win 8ms（<= 25ms，若无因果豁免会被 Win 胜出误杀）

        auto causalFx = winSm.OnRemoteCrossEnter(macCausalReturn, 30'060, 300LL);
        EXPECT_TRUE(!causalFx.glareRejectedRemoteEnter);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_EQ(winSm.ActiveSessionId(), outSid + 1u);
        EXPECT_TRUE(causalFx.hideAndParkLocalCursor.has_value() && !(*causalFx.hideAndParkLocalCursor));
        EXPECT_TRUE(causalFx.warpLocalCursor.has_value());

        // 4) KvmCrossEnterMessage JSON 编解码兼容（带 prevSessionId 往返一致，缺省或 0 不写入键）
        SoftKvm::KvmCrossEnterMessage withPrev{};
        withPrev.sessionId = 15u;
        withPrev.fromHostId = "win-uuid";
        withPrev.targetDisplayKey = "mac-1";
        withPrev.entryX = 2554.0;
        withPrev.entryY = 720.0;
        withPrev.tsMs = 40'000;
        withPrev.unifiedTsUs = 40'000'123LL;
        withPrev.prevSessionId = 14u;
        std::string const jsonWithPrev = SoftKvm::SerializeKvmCrossEnter(withPrev);
        EXPECT_TRUE(jsonWithPrev.find("\"prevSessionId\"") != std::string::npos);
        auto parsedWithPrev = SoftKvm::ParseKvmCrossEnter(jsonWithPrev);
        EXPECT_TRUE(parsedWithPrev.has_value());
        EXPECT_EQ(*parsedWithPrev, withPrev);
        EXPECT_EQ(parsedWithPrev->prevSessionId.value_or(0u), 14u);

        SoftKvm::KvmCrossEnterMessage withoutPrev = withPrev;
        withoutPrev.prevSessionId.reset();
        std::string const jsonWithoutPrev = SoftKvm::SerializeKvmCrossEnter(withoutPrev);
        EXPECT_TRUE(jsonWithoutPrev.find("prevSessionId") == std::string::npos);
        auto parsedWithoutPrev = SoftKvm::ParseKvmCrossEnter(jsonWithoutPrev);
        EXPECT_TRUE(parsedWithoutPrev.has_value());
        EXPECT_TRUE(!parsedWithoutPrev->prevSessionId.has_value());

        SoftKvm::KvmCrossEnterMessage zeroPrev = withPrev;
        zeroPrev.prevSessionId = 0u;
        std::string const jsonZeroPrev = SoftKvm::SerializeKvmCrossEnter(zeroPrev);
        EXPECT_TRUE(jsonZeroPrev.find("prevSessionId") == std::string::npos);
    }

    // 67. P0 回归（用户决策 #2 反例断言）：PooledRemoteFocus 超过 500ms 收到非空物理 0x32 绝不自动 emergency_reclaim 或静默切态
    void TestP0PooledRemoteFocusDoesNotAutoReclaimOnOrphanInput()
    {
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-1"; macDisp.isActive = true;
        macDisp.boundsX = 0; macDisp.boundsY = 0; macDisp.boundsW = 2560; macDisp.boundsH = 1440;
        macDisp.orientedWidthMm = 597.0; macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-1"; winDisp.isActive = true;
        winDisp.boundsX = 0; winDisp.boundsY = 0; winDisp.boundsW = 1920; winDisp.boundsH = 1080;
        winDisp.orientedWidthMm = 597.0; winDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-uuid"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1; macTopo.displays = { macDisp };
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-uuid"; winTopo.os = "windows"; winTopo.activeDisplayCount = 1; winTopo.displays = { winDisp };

        auto layout = PeerLayout::MakeDefaultLayout("mac-uuid", macDisp, "win-uuid", winDisp, 1000);

        SoftKvm::SoftKvmStateMachine winSm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        winSm.Configure(cfg, "win-uuid", "windows");
        winSm.UpdateContext(true, winTopo, macTopo, layout);

        (void)winSm.ToggleCrossingMode(1000);
        auto outFx = winSm.OnLocalCursorAt(0.0, 540.0, -10, 0, 1100, 1100, false, 1'100'000LL, "win-uuid", 0u);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_TRUE(outFx.sendCrossEnter.has_value());
        uint32_t const activeSid = winSm.ActiveSessionId();

        // 超过 500ms 后收到非空物理 0x32 移动帧（模拟真实协议失步现场）
        SoftKvm::KvmInputBatch orphanBatch{};
        orphanBatch.sessionId = 99u;
        orphanBatch.events.push_back(SoftKvm::KvmInputRecord::MakeMouseMove(18, -9));

        auto fx = winSm.OnRemoteInputBatch(orphanBatch, 1800ULL);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_EQ(winSm.ActiveSessionId(), activeSid);
        EXPECT_TRUE(!fx.sendControlSync.has_value());
        EXPECT_TRUE(!fx.setLocalCursorLocked.has_value());
        EXPECT_TRUE(!fx.hideAndParkLocalCursor.has_value());
        EXPECT_TRUE(!fx.warpLocalCursor.has_value());
    }

    // 68. P1 回归：RemoteInjectQueue 入队新 WarpAbsolute / PurgeStaleSessionOps 清理旧停泊 sid==0 WarpAbsolute，严格保留安全释放操作
    void TestP1PurgeZeroSidWarpPreservesSafeReleaseOps()
    {
        // 场景 A：Enqueue 新会话 WarpAbsolute 时清掉未消费的 sid==0 停泊 Warp，保留 sid==0 的 LeftUp / KeyUp
        SoftKvm::RemoteInjectQueue q;
        q.Enqueue({ SoftKvm::PendingInjectKind::WarpAbsolute, false, false, 0, 0, 2158, 1 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseButton, false, false, static_cast<uint16_t>(SoftKvm::MouseButtonCode::Left), 0, 0, 0 });
        q.Enqueue({ SoftKvm::PendingInjectKind::KeyHid, false, false, 0x00E3u, 0, 0, 0 });
        q.Enqueue({ SoftKvm::PendingInjectKind::WarpAbsolute, false, false, 0, 12, 6, 540 });

        auto opsA = q.DrainAll();
        EXPECT_EQ(opsA.size(), 3u);
        EXPECT_EQ(opsA[0].kind, SoftKvm::PendingInjectKind::MouseButton);
        EXPECT_EQ(opsA[0].sessionId, 0u);
        EXPECT_TRUE(!opsA[0].down);
        EXPECT_EQ(opsA[1].kind, SoftKvm::PendingInjectKind::KeyHid);
        EXPECT_EQ(opsA[1].sessionId, 0u);
        EXPECT_EQ(opsA[2].kind, SoftKvm::PendingInjectKind::WarpAbsolute);
        EXPECT_EQ(opsA[2].sessionId, 12u);
        EXPECT_EQ(opsA[2].x, 6);
        EXPECT_EQ(opsA[2].y, 540);

        // 场景 B：切入新受控会话（activeControlledSessionId != 0）调用 PurgeStaleSessionOps，清理旧会话包与残留 sid==0 停泊 Warp，保留 LeftUp / KeyUp
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseMoveRelative, false, false, 0, 11, 15, -5 });
        q.Enqueue({ SoftKvm::PendingInjectKind::WarpAbsolute, false, false, 0, 0, 2158, 1 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseButton, false, false, static_cast<uint16_t>(SoftKvm::MouseButtonCode::Left), 0, 0, 0 });
        q.Enqueue({ SoftKvm::PendingInjectKind::KeyHid, false, false, 0x0004u, 0, 0, 0 });
        q.PurgeStaleSessionOps(12u);

        auto opsB = q.DrainAll();
        EXPECT_EQ(opsB.size(), 2u);
        EXPECT_EQ(opsB[0].kind, SoftKvm::PendingInjectKind::MouseButton);
        EXPECT_EQ(opsB[0].sessionId, 0u);
        EXPECT_EQ(opsB[1].kind, SoftKvm::PendingInjectKind::KeyHid);
        EXPECT_EQ(opsB[1].sessionId, 0u);

        // 场景 C：退出受控态调用 PurgeStaleSessionOps(0) 时不误删刚入队的反向源端拖拽停泊 Warp (sid==0) 与安全释放操作
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseMoveRelative, false, false, 0, 12, 20, 0 });
        q.Enqueue({ SoftKvm::PendingInjectKind::WarpAbsolute, false, false, 0, 0, 2158, 1 });
        q.Enqueue({ SoftKvm::PendingInjectKind::MouseButton, false, false, static_cast<uint16_t>(SoftKvm::MouseButtonCode::Left), 0, 0, 0 });
        q.PurgeStaleSessionOps(0u);

        auto opsC = q.DrainAll();
        EXPECT_EQ(opsC.size(), 2u);
        EXPECT_EQ(opsC[0].kind, SoftKvm::PendingInjectKind::WarpAbsolute);
        EXPECT_EQ(opsC[0].sessionId, 0u);
        EXPECT_EQ(opsC[1].kind, SoftKvm::PendingInjectKind::MouseButton);
        EXPECT_EQ(opsC[1].sessionId, 0u);
    }

    // 69. ParkSnapFilter：防止异步 parkWarp 未生效前用 ms.pt - lockAnchorPt 注入 +1499px 大跳变（本地静止钩子语义）
    void TestParkSnapFilterAsyncWarpAndReset()
    {
        SoftKvm::ParkSnapFilter filter;
        // 停泊目标 (2158, 1)，arm 时光标仍在接缝边 (2159, 1500)
        filter.Arm(true, 2159, 1500);
        EXPECT_TRUE(filter.awaitingParkSnap);

        auto d0 = filter.ComputeDelta(
            2159, 1500, 2158, 1,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(d0.first, 0);
        EXPECT_EQ(d0.second, 0);
        EXPECT_TRUE(filter.awaitingParkSnap);

        auto d1 = filter.ComputeDelta(
            2159, 1503, 2158, 1,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(d1.first, 0);
        EXPECT_EQ(d1.second, 3);
        EXPECT_TRUE(filter.awaitingParkSnap);

        // 抵达停泊点 (2158, 1) (<= 32px) 后自动退出 awaitingParkSnap 并恢复锚点差值
        auto dSnap = filter.ComputeDelta(
            2158, 1, 2158, 1,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dSnap.first, 0);
        EXPECT_EQ(dSnap.second, 0);
        EXPECT_TRUE(!filter.awaitingParkSnap);

        auto dAfter = filter.ComputeDelta(
            2161, 3, 2158, 1,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dAfter.first, 3);
        EXPECT_EQ(dAfter.second, 2);

        // 边界 <= 32px 也会退出 awaitingParkSnap
        filter.Arm(true, 2159, 1500);
        auto dBoundary = filter.ComputeDelta(
            2190, 33, 2158, 1,
            32,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dBoundary.first, 32);
        EXPECT_EQ(dBoundary.second, 32);
        EXPECT_TRUE(!filter.awaitingParkSnap);

        // Arm(false, 0, 0)：首帧仅记录位置输出 (0, 0)，绝不注入跳变
        filter.Arm(false, 0, 0);
        auto dFirst = filter.ComputeDelta(
            2159, 1500, 2158, 1,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dFirst.first, 0);
        EXPECT_EQ(dFirst.second, 0);
        EXPECT_TRUE(filter.awaitingParkSnap);
        auto dSecond = filter.ComputeDelta(
            2162, 1501, 2158, 1,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dSecond.first, 3);
        EXPECT_EQ(dSecond.second, 1);

        filter.Reset();
        EXPECT_TRUE(!filter.awaitingParkSnap);
        EXPECT_TRUE(!filter.hasLastHookPt);
        EXPECT_EQ(filter.lastHookX, 0);
        EXPECT_EQ(filter.lastHookY, 0);
    }

    // 69b. ParkSnapFilter 回归：InputService MouseMoveRel 伪大位移拦截与停泊后离群伪帧单帧丢弃保护
    void TestParkSnapFilterRearmAndMouseMoveRelGuard()
    {
        SoftKvm::ParkSnapFilter filter;
        // 模拟停泊目标 (2158, 1)，旧版 InputService 未重启时仍携带伪 raw=(0, +1819) 的 MouseMoveRel 事件
        MiDisplay::InputService::HookEvent relEv{};
        relEv.kind = MiDisplay::InputService::HookEventKind::MouseMoveRel;
        relEv.x = 2156;
        relEv.y = 1820;
        relEv.dx = 0;
        relEv.dy = 1819;

        // 场景 A：awaitingParkSnap == true 时忽略伪 raw，仅按 pt 计算静止增量（cursorStationary=true）
        filter.Arm(true, 2156, 1820);
        auto d0 = filter.ComputeDelta(
            relEv.x, relEv.y, 2158, 1,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(d0.first, 0);
        EXPECT_EQ(d0.second, 0);
        EXPECT_TRUE(filter.awaitingParkSnap);
        int64_t const filterDiff0 = (std::max)(
            std::llabs(static_cast<int64_t>(relEv.dx) - static_cast<int64_t>(d0.first)),
            std::llabs(static_cast<int64_t>(relEv.dy) - static_cast<int64_t>(d0.second)));
        EXPECT_TRUE(filterDiff0 >= 64);

        relEv.y = 1824;
        relEv.dx = -2;
        relEv.dy = 1823;
        auto d1 = filter.ComputeDelta(
            relEv.x, relEv.y, 2158, 1,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(d1.first, 0);
        EXPECT_EQ(d1.second, 4);
        EXPECT_TRUE(filter.awaitingParkSnap);

        // 抵达停泊角 (2158, 1) 后退出 awaitingParkSnap
        auto dParked = filter.ComputeDelta(
            2158, 1, 2158, 1,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dParked.first, 0);
        EXPECT_EQ(dParked.second, 0);
        EXPECT_TRUE(!filter.awaitingParkSnap);

        // 场景 B：awaitingParkSnap == false 后收到停泊前离群陈旧坐标 (> rearmDist)
        // 静止态单帧丢弃并标记 StationaryParkedOutlier，绝不重入 awaitingParkSnap 污染后续减速帧
        auto dStale = filter.ComputeDelta(
            2156, 1820, 2158, 1,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dStale.first, 0);
        EXPECT_EQ(dStale.second, 0);
        EXPECT_TRUE(!filter.awaitingParkSnap);
        EXPECT_EQ(filter.lastFilterReason, SoftKvm::ParkSnapFilterReason::StationaryParkedOutlier);

        // 紧随其后的正常停泊锚点微移继续精准输出 pt - anchor
        auto dAfterOutlier = filter.ComputeDelta(
            2160, 5, 2158, 1,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dAfterOutlier.first, 2);
        EXPECT_EQ(dAfterOutlier.second, 4);
        EXPECT_TRUE(!filter.awaitingParkSnap);

        // 场景 C：rearmDist 边界（== 128 放行，== 129 触发离群单帧丢弃）与 int32 极值防溢出
        auto dAtRearm = filter.ComputeDelta(2158, 129, 2158, 1, 32, 128, /*cursorStationary=*/true);
        EXPECT_EQ(dAtRearm.first, 0);
        EXPECT_EQ(dAtRearm.second, 128);
        EXPECT_TRUE(!filter.awaitingParkSnap);

        auto dOverRearm = filter.ComputeDelta(2158, 130, 2158, 1, 32, 128, /*cursorStationary=*/true);
        EXPECT_EQ(dOverRearm.first, 0);
        EXPECT_EQ(dOverRearm.second, 0);
        EXPECT_TRUE(!filter.awaitingParkSnap);
        EXPECT_EQ(filter.lastFilterReason, SoftKvm::ParkSnapFilterReason::StationaryParkedOutlier);

        filter.Reset();
        auto dCustomRearm = filter.ComputeDelta(2158, 66, 2158, 1, 32, 64, /*cursorStationary=*/true);
        EXPECT_EQ(dCustomRearm.first, 0);
        EXPECT_EQ(dCustomRearm.second, 0);
        EXPECT_TRUE(!filter.awaitingParkSnap);
        EXPECT_EQ(filter.lastFilterReason, SoftKvm::ParkSnapFilterReason::StationaryParkedOutlier);

        filter.Reset();
        auto dExtremeStationary = filter.ComputeDelta(
            INT32_MIN, INT32_MAX, INT32_MAX, INT32_MIN,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dExtremeStationary.first, 0);
        EXPECT_EQ(dExtremeStationary.second, 0);
        EXPECT_EQ(filter.lastFilterReason, SoftKvm::ParkSnapFilterReason::StationaryParkedOutlier);

        filter.Reset();
        auto dExtremeAbs = filter.ComputeDelta(
            INT32_MIN, INT32_MAX, INT32_MAX, INT32_MIN,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/false);
        EXPECT_EQ(dExtremeAbs.first, 0);
        EXPECT_EQ(dExtremeAbs.second, 0);
        EXPECT_TRUE(filter.awaitingParkSnap);
        EXPECT_EQ(filter.lastHookX, INT32_MIN);
        EXPECT_EQ(filter.lastHookY, INT32_MAX);

        // 场景 D：Arm(false, 0, 0) 后首帧即使为伪大位移 MouseMoveRel 也输出 (0, 0) 并建立静止基线
        filter.Arm(false, 0, 0);
        auto dNoInit0 = filter.ComputeDelta(
            2156, 1820, 2158, 1,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dNoInit0.first, 0);
        EXPECT_EQ(dNoInit0.second, 0);
        EXPECT_TRUE(filter.awaitingParkSnap);
        EXPECT_EQ(filter.lastFilterReason, SoftKvm::ParkSnapFilterReason::StationaryPreParkInit);
        auto dNoInit1 = filter.ComputeDelta(
            2159, 1821, 2158, 1,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dNoInit1.first, 3);
        EXPECT_EQ(dNoInit1.second, 1);
    }

    // 70. ReconcileAutoPool：默认常驻共享池、双端同时上线 LWW 无震荡、3xEsc 暂停与多路径恢复
    void TestReconcileAutoPoolAndEmergencyReclaimPauseResume()
    {
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-1"; macDisp.isActive = true;
        macDisp.boundsX = 0; macDisp.boundsY = 0; macDisp.boundsW = 2560; macDisp.boundsH = 1440;
        macDisp.orientedWidthMm = 597.0; macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-1"; winDisp.isActive = true;
        winDisp.boundsX = 0; winDisp.boundsY = 0; winDisp.boundsW = 1920; winDisp.boundsH = 1080;
        winDisp.orientedWidthMm = 597.0; winDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-uuid"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1; macTopo.displays = { macDisp };
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-uuid"; winTopo.os = "windows"; winTopo.activeDisplayCount = 1; winTopo.displays = { winDisp };
        auto layout = PeerLayout::MakeDefaultLayout("mac-uuid", macDisp, "win-uuid", winDisp, 1000);

        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        SoftKvm::SoftKvmStateMachine winSm;
        SoftKvm::SoftKvmStateMachine macSm;
        winSm.Configure(cfg, "win-uuid", "windows");
        macSm.Configure(cfg, "mac-uuid", "macos");
        winSm.UpdateContext(true, winTopo, macTopo, layout);
        macSm.UpdateContext(true, macTopo, winTopo, layout);

        // 双端同时上线调用 ReconcileAutoPool(2000) -> 确定性收敛到 activeFocus = mac-uuid
        auto winAuto = winSm.ReconcileAutoPool(2000);
        auto macAuto = macSm.ReconcileAutoPool(2000);
        EXPECT_TRUE(winSm.IsPooled() && winAuto.sendControlSync.has_value());
        EXPECT_TRUE(macSm.IsPooled() && macAuto.sendControlSync.has_value());
        winSm.OnRemoteControlSync(*macAuto.sendControlSync, 2001ULL);
        macSm.OnRemoteControlSync(*winAuto.sendControlSync, 2001ULL);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_EQ(winSm.ActiveFocusHostId(), std::string("mac-uuid"));
        EXPECT_EQ(macSm.ActiveFocusHostId(), std::string("mac-uuid"));

        // 3xEsc 紧急收回 -> 暂停自动入池
        auto reclaimFx = winSm.OnEmergencyReclaim(2100);
        EXPECT_TRUE(winSm.EmergencyReclaimPausedAutoPool());
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        auto blocked = winSm.ReconcileAutoPool(2150);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(!blocked.sendControlSync.has_value());
        EXPECT_TRUE(reclaimFx.sendControlSync.has_value());

        // 对端接收 emergency_reclaim 后同样暂停自动入池
        macSm.OnRemoteControlSync(*reclaimFx.sendControlSync, 2110ULL);
        EXPECT_TRUE(macSm.EmergencyReclaimPausedAutoPool());
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::Locked);

        // 路径 1：用户手动 ToggleCrossingMode 重入 -> 清除暂停
        auto manualResume = winSm.ToggleCrossingMode(2200);
        EXPECT_TRUE(!winSm.EmergencyReclaimPausedAutoPool());
        EXPECT_EQ(winSm.CurrentPoolMode(), SoftKvm::PoolMode::PooledOpen);
        EXPECT_TRUE(manualResume.sendControlSync.has_value());

        // 路径 2：对端收到 crossing_mode_sync(crossingActive: true) -> 清除暂停
        macSm.OnRemoteControlSync(*manualResume.sendControlSync, 2210ULL);
        EXPECT_TRUE(!macSm.EmergencyReclaimPausedAutoPool());
        EXPECT_TRUE(macSm.IsPooled());

        // 路径 3：再次 3xEsc 后断连重连 -> 清除暂停并允许 ReconcileAutoPool 重入
        winSm.OnEmergencyReclaim(2300);
        EXPECT_TRUE(winSm.EmergencyReclaimPausedAutoPool());
        winSm.UpdateContext(false, winTopo, std::nullopt, layout);
        winSm.UpdateContext(true, winTopo, macTopo, layout);
        EXPECT_TRUE(!winSm.EmergencyReclaimPausedAutoPool());
        auto afterReconnect = winSm.ReconcileAutoPool(2400);
        EXPECT_EQ(winSm.CurrentPoolMode(), SoftKvm::PoolMode::PooledOpen);
        EXPECT_TRUE(afterReconnect.sendControlSync.has_value());

        // 内部原因不置暂停标志且静默
        auto internalFx = winSm.OnEmergencyReclaim(2500, "calibration_end", false, false);
        EXPECT_TRUE(!winSm.EmergencyReclaimPausedAutoPool());
        EXPECT_TRUE(!internalFx.notifyCrossing.has_value());
    }

    // 71. 方案 A 单一快捷键：PooledLocalFocus 与 PooledRemoteFocus 下 ToggleCursorLock 均保持焦点与会话不变
    void TestOptionACursorLockHotkeyPreservesFocusAndSession()
    {
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-1"; macDisp.isActive = true;
        macDisp.boundsX = 0; macDisp.boundsY = 0; macDisp.boundsW = 2560; macDisp.boundsH = 1440;
        macDisp.orientedWidthMm = 597.0; macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-1"; winDisp.isActive = true;
        winDisp.boundsX = 0; winDisp.boundsY = 0; winDisp.boundsW = 1920; winDisp.boundsH = 1080;
        winDisp.orientedWidthMm = 597.0; winDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-uuid"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1; macTopo.displays = { macDisp };
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-uuid"; winTopo.os = "windows"; winTopo.activeDisplayCount = 1; winTopo.displays = { winDisp };
        auto layout = PeerLayout::MakeDefaultLayout("mac-uuid", macDisp, "win-uuid", winDisp, 1000);

        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        SoftKvm::SoftKvmStateMachine winSm;
        winSm.Configure(cfg, "win-uuid", "windows");
        winSm.UpdateContext(true, winTopo, macTopo, layout);

        // PooledLocalFocus 下锁定/解锁
        (void)winSm.ReconcileAutoPool(1000);
        uint32_t const localSid = winSm.ActiveSessionId();
        auto lockLocal = winSm.ToggleCursorLock(1050);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_EQ(winSm.CurrentPoolMode(), SoftKvm::PoolMode::PooledCursorLocked);
        EXPECT_EQ(winSm.ActiveFocusHostId(), std::string("win-uuid"));
        EXPECT_EQ(winSm.ActiveSessionId(), localSid);
        EXPECT_TRUE(!lockLocal.setLocalCursorLocked.has_value());
        EXPECT_TRUE(!lockLocal.hideAndParkLocalCursor.has_value());
        EXPECT_TRUE(lockLocal.sendControlSync.has_value());
        EXPECT_TRUE(lockLocal.sendControlSync->crossingActive.value_or(false));
        EXPECT_TRUE(lockLocal.sendControlSync->cursorLockedOnPeer.value_or(false));
        EXPECT_TRUE(!winSm.EvaluateEdgeGlow(1.0, 540.0).visible);

        auto unlockLocal = winSm.ToggleCursorLock(1100);
        EXPECT_EQ(winSm.CurrentPoolMode(), SoftKvm::PoolMode::PooledOpen);
        EXPECT_EQ(winSm.ActiveFocusHostId(), std::string("win-uuid"));
        EXPECT_EQ(winSm.ActiveSessionId(), localSid);
        EXPECT_TRUE(unlockLocal.sendControlSync.has_value());
        EXPECT_TRUE(!unlockLocal.sendControlSync->cursorLockedOnPeer.value_or(true));
        EXPECT_TRUE(winSm.EvaluateEdgeGlow(1.0, 540.0).visible);

        // PooledRemoteFocus 下锁定/解锁：绝不退回焦点或发出解锁停泊副作用
        auto crossFx = winSm.OnLocalCursorAt(0.0, 540.0, -10, 0, 1200, 1200);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_TRUE(crossFx.sendCrossEnter.has_value());
        uint32_t const remoteSid = winSm.ActiveSessionId();
        auto lockRemote = winSm.ToggleCursorLock(1250);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_EQ(winSm.CurrentPoolMode(), SoftKvm::PoolMode::PooledCursorLocked);
        EXPECT_EQ(winSm.ActiveFocusHostId(), std::string("mac-uuid"));
        EXPECT_EQ(winSm.ActiveSessionId(), remoteSid);
        EXPECT_TRUE(!lockRemote.setLocalCursorLocked.has_value());
        EXPECT_TRUE(!lockRemote.hideAndParkLocalCursor.has_value());
        EXPECT_TRUE(lockRemote.sendControlSync.has_value());
        EXPECT_TRUE(lockRemote.sendControlSync->cursorLockedOnPeer.value_or(false));

        auto unlockRemote = winSm.ToggleCursorLock(1300);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_EQ(winSm.CurrentPoolMode(), SoftKvm::PoolMode::PooledOpen);
        EXPECT_EQ(winSm.ActiveFocusHostId(), std::string("mac-uuid"));
        EXPECT_EQ(winSm.ActiveSessionId(), remoteSid);
        EXPECT_TRUE(!unlockRemote.setLocalCursorLocked.has_value());
        EXPECT_TRUE(!unlockRemote.hideAndParkLocalCursor.has_value());
        EXPECT_TRUE(unlockRemote.sendControlSync.has_value());
        EXPECT_TRUE(!unlockRemote.sendControlSync->cursorLockedOnPeer.value_or(true));
    }

    // 72. 0x34 emergency_reclaim 扩展 JSON（initiatorOs / cancelledItems）round-trip、空数组保留与旧包兼容
    void TestEmergencyReclaimWireCodecAndLegacyCompat()
    {
        auto msg = SoftKvm::MakeEmergencyReclaimMessage(
            42u,
            "emergency_reclaim",
            1700000000123LL,
            2,
            "win-uuid",
            "win-uuid",
            "windows",
            std::vector<std::string>{ "crossing", "cursor_lock", "held_inputs", "drag" });
        std::string const json = SoftKvm::SerializeKvmControlSync(msg);
        auto parsed = SoftKvm::ParseKvmControlSync(json);
        EXPECT_TRUE(parsed.has_value());
        EXPECT_EQ(*parsed, msg);
        EXPECT_TRUE(parsed->initiatorOs.has_value());
        EXPECT_EQ(*parsed->initiatorOs, std::string("windows"));
        EXPECT_TRUE(parsed->cancelledItems.has_value());
        EXPECT_EQ(parsed->cancelledItems->size(), 4u);

        // 显式空数组不得误解析为 std::nullopt
        auto emptyMsg = SoftKvm::MakeEmergencyReclaimMessage(
            0u, "emergency_reclaim", 1700000000500LL, 2, "win-uuid", "win-uuid", "windows", std::vector<std::string>{});
        std::string const emptyJson = SoftKvm::SerializeKvmControlSync(emptyMsg);
        EXPECT_TRUE(emptyJson.find("\"cancelledItems\":[]") != std::string::npos);
        auto parsedEmpty = SoftKvm::ParseKvmControlSync(emptyJson);
        EXPECT_TRUE(parsedEmpty.has_value());
        EXPECT_TRUE(parsedEmpty->cancelledItems.has_value());
        EXPECT_TRUE(parsedEmpty->cancelledItems->empty());

        // 缺失新字段的旧包保持 std::nullopt
        auto legacy = SoftKvm::ParseKvmControlSync("{\"sessionId\":9,\"action\":\"emergency_reclaim\",\"targetDisplayKey\":\"\"}");
        EXPECT_TRUE(legacy.has_value());
        EXPECT_TRUE(!legacy->initiatorOs.has_value());
        EXPECT_TRUE(!legacy->cancelledItems.has_value());
    }

    // 73. PooledLocalFocus(sid==0) 接收带非零 sid 的 emergency_reclaim，合并去重 cancelledItems 并发全端通知
    void TestPooledLocalFocusZeroSidReceivesEmergencyReclaimAndMergesItems()
    {
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-1"; macDisp.isActive = true;
        macDisp.boundsX = 0; macDisp.boundsY = 0; macDisp.boundsW = 2560; macDisp.boundsH = 1440;
        macDisp.orientedWidthMm = 597.0; macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-1"; winDisp.isActive = true;
        winDisp.boundsX = 0; winDisp.boundsY = 0; winDisp.boundsW = 1920; winDisp.boundsH = 1080;
        winDisp.orientedWidthMm = 597.0; winDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-uuid"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1; macTopo.displays = { macDisp };
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-uuid"; winTopo.os = "windows"; winTopo.activeDisplayCount = 1; winTopo.displays = { winDisp };
        auto layout = PeerLayout::MakeDefaultLayout("mac-uuid", macDisp, "win-uuid", winDisp, 1000);

        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        SoftKvm::SoftKvmStateMachine winSm;
        winSm.Configure(cfg, "win-uuid", "windows");
        winSm.UpdateContext(true, winTopo, macTopo, layout);

        // 进入 PooledLocalFocus 但模拟 activeSessionId == 0
        auto syncIn = SoftKvm::MakeCrossingModeSyncMessage(
            0u, true, true, 2000LL, "toggle_on", 2, "mac-uuid", "mac-uuid", "win-uuid");
        winSm.OnRemoteControlSync(syncIn, 2000ULL);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_EQ(winSm.ActiveSessionId(), 0u);
        EXPECT_EQ(winSm.CurrentPoolMode(), SoftKvm::PoolMode::PooledCursorLocked);

        // 接收对端来自 PooledRemoteFocus(sid=42) 的 emergency_reclaim，必须不丢弃并合并本地 held_inputs / drag / cursor_lock
        auto remoteReclaim = SoftKvm::MakeEmergencyReclaimMessage(
            42u, "emergency_reclaim", 2050LL, 2, "mac-uuid", "mac-uuid", "macos",
            std::vector<std::string>{ "crossing" });
        EXPECT_TRUE(winSm.ShouldAcceptEmergencyReclaim(remoteReclaim));
        auto rxFx = winSm.OnRemoteControlSync(remoteReclaim, 2050ULL, /*localHeldInputs=*/true, /*localActiveDrag=*/true);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(winSm.EmergencyReclaimPausedAutoPool());
        EXPECT_TRUE(rxFx.notifyCrossing.has_value());
        EXPECT_EQ(rxFx.notifyCrossing->initiatorHostId.value_or(""), std::string("mac-uuid"));
        EXPECT_EQ(rxFx.notifyCrossing->initiatorOs.value_or(""), std::string("macos"));
        std::vector<std::string> const expectedMerged = { "crossing", "cursor_lock", "held_inputs", "drag" };
        EXPECT_TRUE(rxFx.notifyCrossing->cancelledItems.has_value());
        EXPECT_EQ(*rxFx.notifyCrossing->cancelledItems, expectedMerged);

        // 旧包缺少 cancelledItems -> 按接收端当时真实状态回退
        (void)winSm.ReconcileAutoPool(2100);
        winSm.ToggleCrossingMode(2100);
        winSm.ToggleCursorLock(2110);
        auto legacyReclaim = SoftKvm::MakeEmergencyReclaimMessage(winSm.ActiveSessionId());
        auto legacyFx = winSm.OnRemoteControlSync(legacyReclaim, 2120ULL, /*localHeldInputs=*/true, /*localActiveDrag=*/false);
        EXPECT_TRUE(legacyFx.notifyCrossing.has_value());
        EXPECT_TRUE(legacyFx.notifyCrossing->cancelledItems.has_value());
        std::vector<std::string> const expectedFallback = { "crossing", "cursor_lock", "held_inputs" };
        EXPECT_EQ(*legacyFx.notifyCrossing->cancelledItems, expectedFallback);

        // 发起端本机在 PooledRemoteFocus 触发 -> 同时产出本机通知与线包
        winSm.ToggleCrossingMode(2200);
        (void)winSm.OnLocalCursorAt(0.0, 540.0, -10, 0, 2210, 2210);
        auto localFx = winSm.OnEmergencyReclaim(2220, "emergency_reclaim", /*hasHeldInputs=*/true, /*hasActiveDrag=*/false);
        std::vector<std::string> const expectedLocal = { "crossing", "held_inputs" };
        EXPECT_TRUE(localFx.sendControlSync.has_value());
        EXPECT_EQ(localFx.sendControlSync->initiatorHostId.value_or(""), std::string("win-uuid"));
        EXPECT_EQ(localFx.sendControlSync->initiatorOs.value_or(""), std::string("windows"));
        EXPECT_TRUE(localFx.sendControlSync->cancelledItems.has_value());
        EXPECT_EQ(*localFx.sendControlSync->cancelledItems, expectedLocal);
        EXPECT_TRUE(localFx.notifyCrossing.has_value());
        EXPECT_TRUE(localFx.notifyCrossing->cancelledItems.has_value());
        EXPECT_EQ(*localFx.notifyCrossing->cancelledItems, expectedLocal);

        // 空闲态 3xEsc -> 空数组 cancelledItems 仍正常产生本机通知与线包
        auto idleFx = winSm.OnEmergencyReclaim(2300);
        EXPECT_TRUE(idleFx.sendControlSync.has_value());
        EXPECT_TRUE(idleFx.sendControlSync->cancelledItems.has_value());
        EXPECT_TRUE(idleFx.sendControlSync->cancelledItems->empty());
        EXPECT_TRUE(idleFx.notifyCrossing.has_value());
        EXPECT_TRUE(idleFx.notifyCrossing->cancelledItems.has_value());
        EXPECT_TRUE(idleFx.notifyCrossing->cancelledItems->empty());

        // 内部原因消息 -> 静默且不暂停自动入池
        winSm.ToggleCrossingMode(2400);
        auto appTermMsg = SoftKvm::MakeEmergencyReclaimMessage(winSm.ActiveSessionId(), "app_terminate");
        auto appTermFx = winSm.OnRemoteControlSync(appTermMsg, 2410ULL, true, true);
        EXPECT_TRUE(!appTermFx.notifyCrossing.has_value());
        EXPECT_TRUE(!winSm.EmergencyReclaimPausedAutoPool());
    }

    // 74. EDID 出厂周/年（bytes[16..17]）解析与边界值校验
    void TestEdidManufactureWeekYearParsing()
    {
        auto makeBaseEdid = []() {
            std::array<uint8_t, 128> edid{};
            edid[0] = 0x00;
            edid[1] = 0xFF;
            edid[2] = 0xFF;
            edid[3] = 0xFF;
            edid[4] = 0xFF;
            edid[5] = 0xFF;
            edid[6] = 0xFF;
            edid[7] = 0x00;
            // serialNumber = 0x01020304 (LE)
            edid[12] = 0x04;
            edid[13] = 0x03;
            edid[14] = 0x02;
            edid[15] = 0x01;
            // basic cm fallback: 60cm x 34cm -> 600mm x 340mm
            edid[21] = 60;
            edid[22] = 34;
            return edid;
        };

        // 1) 有效周/年（week=19, year=1990+35=2025）+ DTD1 提前返回路径也必须完整填充
        auto edidDtd = makeBaseEdid();
        edidDtd[16] = 19;
        edidDtd[17] = 35;
        // DTD #1 pixel clock != 0, hMm = 597 (0x255), vMm = 336 (0x150)
        edidDtd[54] = 0x02;
        edidDtd[55] = 0x3A;
        edidDtd[66] = 0x55;
        edidDtd[67] = 0x50;
        edidDtd[68] = 0x21;
        auto infoDtd = SystemDisplay::ParseEdidPhysicalInfo(edidDtd.data(), edidDtd.size());
        EXPECT_EQ(infoDtd.serialNumber, 0x01020304u);
        EXPECT_EQ(infoDtd.manufactureWeek, 19);
        EXPECT_EQ(infoDtd.manufactureYear, 2025);
        EXPECT_NEAR(infoDtd.widthMm, 597.0, 0.01);
        EXPECT_NEAR(infoDtd.heightMm, 336.0, 0.01);

        // 2) 基本参数 cm 回退路径（无 DTD1）同样解析周/年
        auto edidCm = makeBaseEdid();
        edidCm[16] = 1;
        edidCm[17] = 0; // 1990
        auto infoCm = SystemDisplay::ParseEdidPhysicalInfo(edidCm.data(), edidCm.size());
        EXPECT_EQ(infoCm.manufactureWeek, 1);
        EXPECT_EQ(infoCm.manufactureYear, 1990);
        EXPECT_NEAR(infoCm.widthMm, 600.0, 0.01);

        // 3) edid[16]=0 / 0xFF / 55 -> manufactureWeek=0；edid[16]=54 合法边界；edid[17]=255 -> 2245
        auto edidZeroWeek = makeBaseEdid();
        edidZeroWeek[16] = 0;
        edidZeroWeek[17] = 35;
        auto infoZero = SystemDisplay::ParseEdidPhysicalInfo(edidZeroWeek.data(), edidZeroWeek.size());
        EXPECT_EQ(infoZero.manufactureWeek, 0);
        EXPECT_EQ(infoZero.manufactureYear, 2025);

        auto edidModelYear = makeBaseEdid();
        edidModelYear[16] = 0xFF;
        edidModelYear[17] = 36;
        auto infoModelYear = SystemDisplay::ParseEdidPhysicalInfo(edidModelYear.data(), edidModelYear.size());
        EXPECT_EQ(infoModelYear.manufactureWeek, 0);
        EXPECT_EQ(infoModelYear.manufactureYear, 2026);

        auto edidOutOfRangeWeek = makeBaseEdid();
        edidOutOfRangeWeek[16] = 55;
        edidOutOfRangeWeek[17] = 255;
        auto infoOor = SystemDisplay::ParseEdidPhysicalInfo(edidOutOfRangeWeek.data(), edidOutOfRangeWeek.size());
        EXPECT_EQ(infoOor.manufactureWeek, 0);
        EXPECT_EQ(infoOor.manufactureYear, 2245);

        auto edidMaxWeek = makeBaseEdid();
        edidMaxWeek[16] = 54;
        edidMaxWeek[17] = 35;
        auto infoMaxWeek = SystemDisplay::ParseEdidPhysicalInfo(edidMaxWeek.data(), edidMaxWeek.size());
        EXPECT_EQ(infoMaxWeek.manufactureWeek, 54);
        EXPECT_EQ(infoMaxWeek.manufactureYear, 2025);

        SystemDisplay::DisplayInfo defaultDisp{};
        EXPECT_EQ(defaultDisp.manufactureWeek, 0);
        EXPECT_EQ(defaultDisp.manufactureYear, 0);
    }

    // 75. P0 ParkSnapFilter: awaitingParkSnap 期间 (+2167, -689) 跨屏/陈旧帧巨幅跳变必须归零并重对齐，微移与停泊抵达不受影响
    void TestParkSnapFilterAwaitingParkDiscontinuitySuppression()
    {
        SoftKvm::ParkSnapFilter filter;
        // 停泊目标在副屏右上安全角 (4478, 1)，跨出瞬间 armed 于 (0, 690)
        filter.Arm(true, 0, 690);
        EXPECT_TRUE(filter.awaitingParkSnap);
        EXPECT_TRUE(filter.hasLastHookPt);
        EXPECT_EQ(filter.lastHookX, 0);
        EXPECT_EQ(filter.lastHookY, 690);

        // 停泊未完成时突发 (+2167, -689) 跨屏/陈旧帧跳变至 (2167, 1)（仍远大于 maxSnapDist=32）
        auto dSpike = filter.ComputeDelta(2167, 1, 4478, 1);
        EXPECT_EQ(dSpike.first, 0);
        EXPECT_EQ(dSpike.second, 0);
        EXPECT_TRUE(filter.awaitingParkSnap);
        EXPECT_TRUE(filter.hasLastHookPt);
        EXPECT_EQ(filter.lastHookX, 2167);
        EXPECT_EQ(filter.lastHookY, 1);

        // 重对齐后紧随的 1-4px 真实微移必须精确输出 {dx, dy}
        auto dMicro1 = filter.ComputeDelta(2169, 2, 4478, 1);
        EXPECT_EQ(dMicro1.first, 2);
        EXPECT_EQ(dMicro1.second, 1);
        EXPECT_TRUE(filter.awaitingParkSnap);

        auto dMicro2 = filter.ComputeDelta(2166, 6, 4478, 1);
        EXPECT_EQ(dMicro2.first, -3);
        EXPECT_EQ(dMicro2.second, 4);
        EXPECT_TRUE(filter.awaitingParkSnap);

        // 抵达真正停泊角 (4478, 1) 并切入服务静止态 MouseMoveRel（cursorStationary=true）后正常结束 awaitingParkSnap
        auto dSnap = filter.ComputeDelta(
            4478, 1, 4478, 1,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dSnap.first, 0);
        EXPECT_EQ(dSnap.second, 0);
        EXPECT_TRUE(!filter.awaitingParkSnap);

        // 停泊完成后锚点相对增量正常工作
        auto dAfter = filter.ComputeDelta(
            4480, 3, 4478, 1,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dAfter.first, 2);
        EXPECT_EQ(dAfter.second, 2);
    }

    // 76. P0 StateMachineEffects::parkSourceDisplay: 接缝跨出时必须携带源显示器描述符供安全停泊角解析
    void TestStateMachineEffectsParkSourceDisplayPropagation()
    {
        PeerProtocol::PeerDisplayDescriptor winLeft{};
        winLeft.displayKey = "win-disp-left";
        winLeft.name = "Win Left";
        winLeft.boundsX = 0.0;
        winLeft.boundsY = 0.0;
        winLeft.boundsW = 2560.0;
        winLeft.boundsH = 1440.0;
        winLeft.pixelWidth = 2560;
        winLeft.pixelHeight = 1440;
        winLeft.orientedWidthMm = 597.0;
        winLeft.orientedHeightMm = 336.0;
        winLeft.isActive = true;
        winLeft.isPrimary = true;

        PeerProtocol::PeerDisplayDescriptor winRight{};
        winRight.displayKey = "win-disp-right";
        winRight.name = "Win Right";
        winRight.boundsX = 2560.0;
        winRight.boundsY = 0.0;
        winRight.boundsW = 1920.0;
        winRight.boundsH = 1080.0;
        winRight.pixelWidth = 1920;
        winRight.pixelHeight = 1080;
        winRight.orientedWidthMm = 527.0;
        winRight.orientedHeightMm = 296.0;
        winRight.isActive = true;

        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-disp-1";
        macDisp.name = "Mac Main";
        macDisp.boundsX = 0.0;
        macDisp.boundsY = 0.0;
        macDisp.boundsW = 1920.0;
        macDisp.boundsH = 1080.0;
        macDisp.pixelWidth = 1920;
        macDisp.pixelHeight = 1080;
        macDisp.orientedWidthMm = 527.0;
        macDisp.orientedHeightMm = 296.0;
        macDisp.isActive = true;
        macDisp.isPrimary = true;

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host";
        winTopo.os = "windows";
        winTopo.activeDisplayCount = 2;
        winTopo.displays = { winLeft, winRight };

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host";
        macTopo.os = "macos";
        macTopo.activeDisplayCount = 1;
        macTopo.displays = { macDisp };

        PeerProtocol::SharedPeerLayout sharedLayout =
            PeerLayout::MakeDefaultLayout("win-host", winRight, "mac-host", macDisp, 1000);
        sharedLayout.adjacency.edgeOnAnchor = "right";
        sharedLayout.adjacency.offsetMm = 0.0;

        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        sm.Configure(cfg, "win-host", "windows");
        sm.UpdateContext(true, winTopo, macTopo, sharedLayout);

        auto toggleFx = sm.ToggleCrossingMode(1000);
        EXPECT_TRUE(toggleFx.sendControlSync.has_value());
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);

        // 从 win-disp-right 右边界 (4479, 540) 向右跨出到 mac-disp-1
        (void)sm.OnLocalCursorAt(4470.0, 540.0, 0, 0, 1005, 1005);
        auto crossFx = sm.OnLocalCursorAt(4479.0, 540.0, 12, 0, 1010, 1010);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_TRUE(crossFx.hideAndParkLocalCursor.value_or(false));
        EXPECT_TRUE(crossFx.parkSourceDisplay.has_value());
        EXPECT_EQ(crossFx.parkSourceDisplay->displayKey, std::string("win-disp-right"));
        EXPECT_NEAR(crossFx.parkSourceDisplay->boundsX, 2560.0, 0.01);
        EXPECT_NEAR(crossFx.parkSourceDisplay->boundsY, 0.0, 0.01);
        EXPECT_NEAR(crossFx.parkSourceDisplay->boundsW, 1920.0, 0.01);
        EXPECT_NEAR(crossFx.parkSourceDisplay->boundsH, 1080.0, 0.01);
    }

    // 77. P1 校准异常退出 2000ms abort_safety 冷却计划与入站同步抑制策略
    void TestCalibrationExitPoolPlanAndAbortCooldownSuppression()
    {
        EXPECT_EQ(SoftKvm::kCalibrationAbortExitAutoPoolBackoffMs, 2000ULL);

        // 1) abort_safety / preserveRequested=false 且 KVM 启用 -> 禁止立即重入并挂 2000ms 退避与入站冷却
        auto const abortPlan = SoftKvm::ResolveCalibrationExitPoolPlan(/*preserveRequested=*/false, /*isKvmEnabled=*/true);
        EXPECT_TRUE(!abortPlan.shouldReconcileAutoPoolImmediately);
        EXPECT_EQ(abortPlan.autoPoolBackoffMs, 2000ULL);
        EXPECT_EQ(abortPlan.incomingSyncCooldownMs, 2000ULL);

        // 2) 正常提交 preserveRequested=true 且 KVM 启用 -> 允许立即自动入池且无退避
        auto const commitPlan = SoftKvm::ResolveCalibrationExitPoolPlan(/*preserveRequested=*/true, /*isKvmEnabled=*/true);
        EXPECT_TRUE(commitPlan.shouldReconcileAutoPoolImmediately);
        EXPECT_EQ(commitPlan.autoPoolBackoffMs, 0ULL);
        EXPECT_EQ(commitPlan.incomingSyncCooldownMs, 0ULL);

        // 3) KVM 禁用时无论 preserveRequested 如何均不立即入池、无退避
        auto const disabledAbort = SoftKvm::ResolveCalibrationExitPoolPlan(/*preserveRequested=*/false, /*isKvmEnabled=*/false);
        EXPECT_TRUE(!disabledAbort.shouldReconcileAutoPoolImmediately);
        EXPECT_EQ(disabledAbort.autoPoolBackoffMs, 0ULL);
        EXPECT_EQ(disabledAbort.incomingSyncCooldownMs, 0ULL);

        auto const disabledCommit = SoftKvm::ResolveCalibrationExitPoolPlan(/*preserveRequested=*/true, /*isKvmEnabled=*/false);
        EXPECT_TRUE(!disabledCommit.shouldReconcileAutoPoolImmediately);
        EXPECT_EQ(disabledCommit.autoPoolBackoffMs, 0ULL);
        EXPECT_EQ(disabledCommit.incomingSyncCooldownMs, 0ULL);

        // 4) 入站同步抑制窗口边界：冷却内抑制 crossingActive=true，到期后放行，且始终放行 crossingActive=false
        uint64_t const cooldownUntil = 1000ULL + abortPlan.incomingSyncCooldownMs;
        EXPECT_TRUE(SoftKvm::ShouldSuppressIncomingPoolSyncDuringAbortCooldown(true, 1003ULL, cooldownUntil));
        EXPECT_TRUE(SoftKvm::ShouldSuppressIncomingPoolSyncDuringAbortCooldown(true, 2999ULL, cooldownUntil));
        EXPECT_TRUE(!SoftKvm::ShouldSuppressIncomingPoolSyncDuringAbortCooldown(true, 3000ULL, cooldownUntil));
        EXPECT_TRUE(!SoftKvm::ShouldSuppressIncomingPoolSyncDuringAbortCooldown(true, 3500ULL, cooldownUntil));
        EXPECT_TRUE(!SoftKvm::ShouldSuppressIncomingPoolSyncDuringAbortCooldown(false, 1003ULL, cooldownUntil));
        EXPECT_TRUE(!SoftKvm::ShouldSuppressIncomingPoolSyncDuringAbortCooldown(true, 1003ULL, 0ULL));
    }

    // 78. M5-W1: ReconcileAutoPool ("auto_pool") 与 ToggleCrossingMode ("toggle_on") 协议语义分离
    void TestReconcileAutoPoolAndToggleCrossingModeReasonSeparation()
    {
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-disp-1"; macDisp.name = "Mac";
        macDisp.boundsX = 0; macDisp.boundsY = 0; macDisp.boundsW = 2560; macDisp.boundsH = 1440;
        macDisp.isPrimary = true; macDisp.isActive = true;
        macDisp.orientedWidthMm = 597.0; macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-disp-1"; winDisp.name = "Win";
        winDisp.boundsX = 0; winDisp.boundsY = 0; winDisp.boundsW = 2560; winDisp.boundsH = 1440;
        winDisp.isPrimary = true; winDisp.isActive = true;
        winDisp.orientedWidthMm = 597.0; winDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-uuid"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1; macTopo.displays = { macDisp };
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-uuid"; winTopo.os = "windows"; winTopo.activeDisplayCount = 1; winTopo.displays = { winDisp };
        auto layout = PeerLayout::MakeDefaultLayout("mac-uuid", macDisp, "win-uuid", winDisp, 1000);

        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;

        SoftKvm::SoftKvmStateMachine winSm;
        winSm.Configure(cfg, "win-uuid", "windows");
        winSm.UpdateContext(true, winTopo, macTopo, layout);

        // 1) ReconcileAutoPool -> reason == "auto_pool"
        auto autoFx = winSm.ReconcileAutoPool(2000);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(autoFx.sendControlSync.has_value());
        EXPECT_EQ(autoFx.sendControlSync->action, std::string(SoftKvm::kControlActionCrossingModeSync));
        EXPECT_TRUE(autoFx.sendControlSync->crossingActive.value_or(false));
        EXPECT_EQ(autoFx.sendControlSync->reason, std::string("auto_pool"));
        EXPECT_TRUE(autoFx.sendControlSync->activeFocusHostId.has_value());
        EXPECT_EQ(*autoFx.sendControlSync->activeFocusHostId, std::string("win-uuid"));
        EXPECT_TRUE(autoFx.notifyCrossing.has_value());
        EXPECT_EQ(autoFx.notifyCrossing->kind, SoftKvm::CrossingNotificationKind::Activated);
        EXPECT_EQ(autoFx.notifyCrossing->reason, std::string("auto_pool"));

        // 2) Toggle OFF -> 退回 Locked 且清零保护窗
        auto offFx = winSm.ToggleCrossingMode(2100);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_EQ(winSm.RecentLocalFocusGuardUntilMs(), 0LL);
        EXPECT_TRUE(offFx.sendControlSync.has_value());
        EXPECT_EQ(offFx.sendControlSync->reason, std::string("toggle_off"));

        // 3) ToggleCrossingMode 从 Locked 开启 -> 仍发 reason == "toggle_on"
        auto toggleFx = winSm.ToggleCrossingMode(2200);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(toggleFx.sendControlSync.has_value());
        EXPECT_EQ(toggleFx.sendControlSync->action, std::string(SoftKvm::kControlActionCrossingModeSync));
        EXPECT_TRUE(toggleFx.sendControlSync->crossingActive.value_or(false));
        EXPECT_EQ(toggleFx.sendControlSync->reason, std::string("toggle_on"));
        EXPECT_TRUE(toggleFx.notifyCrossing.has_value());
        EXPECT_EQ(toggleFx.notifyCrossing->kind, SoftKvm::CrossingNotificationKind::Activated);
        EXPECT_EQ(toggleFx.notifyCrossing->reason, std::string("toggle_on"));
    }

    // 79. M5-W1: TickWatchdog 补全 watchdog_timeout reason、epochMs 推进与 5000ms 本地焦点保护窗
    void TestTickWatchdogReasonEpochAndLocalFocusGuard()
    {
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-disp-1"; macDisp.name = "Mac";
        macDisp.boundsX = 0; macDisp.boundsY = 0; macDisp.boundsW = 2560; macDisp.boundsH = 1440;
        macDisp.isPrimary = true; macDisp.isActive = true;
        macDisp.orientedWidthMm = 597.0; macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-disp-1"; winDisp.name = "Win";
        winDisp.boundsX = 0; winDisp.boundsY = 0; winDisp.boundsW = 2560; winDisp.boundsH = 1440;
        winDisp.isPrimary = true; winDisp.isActive = true;
        winDisp.orientedWidthMm = 597.0; winDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-uuid"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1; macTopo.displays = { macDisp };
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-uuid"; winTopo.os = "windows"; winTopo.activeDisplayCount = 1; winTopo.displays = { winDisp };
        auto layout = PeerLayout::MakeDefaultLayout("mac-uuid", macDisp, "win-uuid", winDisp, 1000);

        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;

        SoftKvm::SoftKvmStateMachine winSm;
        winSm.Configure(cfg, "win-uuid", "windows");
        winSm.UpdateContext(true, winTopo, macTopo, layout);

        // 先通过 ReconcileAutoPool 写入较早 epoch=4000，再由对端跨入激活会话 #88
        (void)winSm.ReconcileAutoPool(4000);
        SoftKvm::KvmCrossEnterMessage fromMac{};
        fromMac.sessionId = 88u;
        fromMac.fromHostId = "mac-uuid";
        fromMac.targetDisplayKey = "win-disp-1";
        fromMac.entryX = 120.0;
        fromMac.entryY = 720.0;
        fromMac.tsMs = 4500;
        (void)winSm.OnRemoteCrossEnter(fromMac, 4500ULL);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);

        auto wdNotExpired = winSm.TickWatchdog(6000ULL);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(!wdNotExpired.sendControlSync.has_value());

        int64_t const prevEpoch = winSm.Ledger().poolEpochMs;
        auto wdExpired = winSm.TickWatchdog(6001ULL);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(wdExpired.runLocalKeyUpSweep);
        EXPECT_TRUE(wdExpired.sendControlSync.has_value());
        EXPECT_EQ(wdExpired.sendControlSync->action, std::string("emergency_reclaim"));
        EXPECT_EQ(wdExpired.sendControlSync->sessionId, 88u);
        EXPECT_EQ(wdExpired.sendControlSync->reason, std::string("watchdog_timeout"));
        EXPECT_TRUE(SoftKvm::IsInternalEmergencyReclaimReason(wdExpired.sendControlSync->reason));
        EXPECT_TRUE(wdExpired.sendControlSync->epochMs > prevEpoch);
        EXPECT_EQ(winSm.Ledger().poolEpochMs, wdExpired.sendControlSync->epochMs);
        EXPECT_EQ(winSm.LastCrossingSyncEpochMs(), wdExpired.sendControlSync->epochMs);
        EXPECT_EQ(winSm.RecentLocalFocusGuardUntilMs(), 6001LL + SoftKvm::kAutoPoolLocalFocusGuardMs);
        EXPECT_TRUE(!winSm.EmergencyReclaimPausedAutoPool());
    }

    // 80. M5-W1: Locked 本地活跃 / 看门狗保护窗内拦截对端 auto_pool 并单次收敛（含双机 0 乒乓证明）
    void TestAutoPoolFocusGuardInterceptionAndZeroPingPong()
    {
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-disp-1"; macDisp.name = "Mac";
        macDisp.boundsX = 0; macDisp.boundsY = 0; macDisp.boundsW = 2560; macDisp.boundsH = 1440;
        macDisp.isPrimary = true; macDisp.isActive = true;
        macDisp.orientedWidthMm = 597.0; macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-disp-1"; winDisp.name = "Win";
        winDisp.boundsX = 0; winDisp.boundsY = 0; winDisp.boundsW = 2560; winDisp.boundsH = 1440;
        winDisp.isPrimary = true; winDisp.isActive = true;
        winDisp.orientedWidthMm = 597.0; winDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-uuid"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1; macTopo.displays = { macDisp };
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-uuid"; winTopo.os = "windows"; winTopo.activeDisplayCount = 1; winTopo.displays = { winDisp };
        auto layout = PeerLayout::MakeDefaultLayout("mac-uuid", macDisp, "win-uuid", winDisp, 1000);

        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;

        // 场景 3a + 3c：Windows 从 PooledLocalFocus 因 TickWatchdog 退回 Locked，1.1s 后收到 Mac auto_pool(focus=mac)
        SoftKvm::SoftKvmStateMachine winSm;
        SoftKvm::SoftKvmStateMachine macSm;
        winSm.Configure(cfg, "win-uuid", "windows");
        macSm.Configure(cfg, "mac-uuid", "macos");
        winSm.UpdateContext(true, winTopo, macTopo, layout);
        macSm.UpdateContext(true, macTopo, winTopo, layout);

        SoftKvm::KvmCrossEnterMessage fromMac{};
        fromMac.sessionId = 41u;
        fromMac.fromHostId = "mac-uuid";
        fromMac.targetDisplayKey = "win-disp-1";
        fromMac.entryX = 120.0;
        fromMac.entryY = 720.0;
        fromMac.tsMs = 10000;
        (void)winSm.OnRemoteCrossEnter(fromMac, 10000ULL);
        auto wdFx = winSm.TickWatchdog(11501ULL);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_EQ(winSm.RecentLocalFocusGuardUntilMs(), 11501LL + SoftKvm::kAutoPoolLocalFocusGuardMs);

        // P0-2 回归：2ms 后收到对端 Mac 回传的 crossing_mode_sync(active=false, reason="watchdog_timeout") 回声，不得清零刚武装的 5s 保护窗
        auto echoMsg = SoftKvm::MakeCrossingModeSyncMessage(
            41u, false, false, wdFx.sendControlSync->epochMs + 1, "watchdog_timeout",
            PeerProtocol::kKvmSymmetricProtocolVersion,
            "mac-uuid", std::nullopt, std::nullopt);
        (void)winSm.OnRemoteControlSync(echoMsg, 11503ULL);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_EQ(winSm.RecentLocalFocusGuardUntilMs(), 11501LL + SoftKvm::kAutoPoolLocalFocusGuardMs);

        // 1.1s 后 Mac 侧自动入池（epoch=20000，模拟对端时钟更快）
        auto macAutoFx = macSm.ReconcileAutoPool(20000);
        EXPECT_TRUE(macAutoFx.sendControlSync.has_value());
        EXPECT_EQ(macAutoFx.sendControlSync->reason, std::string("auto_pool"));

        auto winInterceptFx = winSm.OnRemoteControlSync(*macAutoFx.sendControlSync, 12601ULL);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_EQ(winSm.ActiveFocusHostId(), std::string("win-uuid"));
        EXPECT_TRUE(!winInterceptFx.hideAndParkLocalCursor.value_or(false));
        EXPECT_TRUE(!winInterceptFx.setLocalCursorLocked.value_or(false));
        EXPECT_TRUE(winInterceptFx.sendControlSync.has_value());
        EXPECT_EQ(winInterceptFx.sendControlSync->action, std::string(SoftKvm::kControlActionCrossingModeSync));
        EXPECT_TRUE(winInterceptFx.sendControlSync->crossingActive.value_or(false));
        EXPECT_EQ(winInterceptFx.sendControlSync->reason, std::string("auto_pool_keep_focus"));
        EXPECT_TRUE(winInterceptFx.sendControlSync->activeFocusHostId.has_value());
        EXPECT_EQ(*winInterceptFx.sendControlSync->activeFocusHostId, std::string("win-uuid"));
        EXPECT_TRUE(winInterceptFx.sendControlSync->epochMs >= macAutoFx.sendControlSync->epochMs + 1);
        EXPECT_TRUE(winInterceptFx.notifyCrossing.has_value());
        EXPECT_EQ(winInterceptFx.notifyCrossing->reason, std::string("auto_pool_keep_focus"));

        // 场景 3c：双机对打 —— Mac 收到 auto_pool_keep_focus（更高 epoch）后收敛为 PooledRemoteFocus 且绝不反弹（0 乒乓）
        auto macConvergeFx = macSm.OnRemoteControlSync(*winInterceptFx.sendControlSync, 12605ULL);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_EQ(macSm.ActiveFocusHostId(), std::string("win-uuid"));
        EXPECT_TRUE(!macConvergeFx.sendControlSync.has_value());

        // 场景 3b：Windows 在 Locked 且 5s 内有 RecordLocalPhysicalInput 时拦截对端 auto_pool（含 ASCII 空白/大小写归一化）
        SoftKvm::SoftKvmStateMachine winSm2;
        winSm2.Configure(cfg, "win-uuid", "windows");
        winSm2.UpdateContext(true, winTopo, macTopo, layout);
        winSm2.RecordLocalPhysicalInput(30000);
        EXPECT_EQ(winSm2.LastLocalPhysicalInputMs(), 30000LL);

        auto peerAutoMsg = SoftKvm::MakeCrossingModeSyncMessage(
            90u, true, false, 99999, " AUTO_POOL ",
            PeerProtocol::kKvmSymmetricProtocolVersion,
            "mac-uuid", "mac-uuid", "mac-uuid");
        auto keepFx2 = winSm2.OnRemoteControlSync(peerAutoMsg, 34999ULL);
        EXPECT_EQ(winSm2.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_EQ(winSm2.ActiveFocusHostId(), std::string("win-uuid"));
        EXPECT_TRUE(!keepFx2.hideAndParkLocalCursor.value_or(false));
        EXPECT_TRUE(!keepFx2.setLocalCursorLocked.value_or(false));
        EXPECT_TRUE(keepFx2.sendControlSync.has_value());
        EXPECT_EQ(keepFx2.sendControlSync->reason, std::string("auto_pool_keep_focus"));
        EXPECT_EQ(keepFx2.sendControlSync->epochMs, 100000LL);

        // 场景 3d：Windows 处于 Locked 且 5s 内有物理输入，但收到对端 reason=="auto_pool_keep_focus" -> 正常收敛至 PooledRemoteFocus，绝不反弹
        SoftKvm::SoftKvmStateMachine winSm3;
        winSm3.Configure(cfg, "win-uuid", "windows");
        winSm3.UpdateContext(true, winTopo, macTopo, layout);
        winSm3.RecordLocalPhysicalInput(40000);

        // P0-1 回归：远端注入 (isPhysicalLocalInput=false / 对端 leaseOwner) 及仅传 wallClockMs (nowMs=0) 绝不污染 LastLocalPhysicalInputMs()
        SoftKvm::SoftKvmStateMachine winSmRemoteInject;
        winSmRemoteInject.Configure(cfg, "win-uuid", "windows");
        winSmRemoteInject.UpdateContext(true, winTopo, macTopo, layout);
        (void)winSmRemoteInject.OnLocalCursorAt(
            100.0, 200.0, 5, 0, 1798020233000LL, 50000ULL, false, std::nullopt, "mac-uuid", 0u, false);
        EXPECT_EQ(winSmRemoteInject.LastLocalPhysicalInputMs(), 0LL);
        (void)winSmRemoteInject.OnLocalCursorAt(
            100.0, 200.0, 5, 0, 1798020233000LL, 50001ULL, false, std::nullopt, "mac-uuid", 0u, true);
        EXPECT_EQ(winSmRemoteInject.LastLocalPhysicalInputMs(), 0LL);
        (void)winSmRemoteInject.OnLocalCursorAt(
            100.0, 200.0, 5, 0, 1798020233000LL, 0ULL, false, std::nullopt, "win-uuid", 0u, true);
        EXPECT_EQ(winSmRemoteInject.LastLocalPhysicalInputMs(), 0LL);
        // 仅当物理输入且单调 nowMs>0 且无对端租约时才更新
        (void)winSmRemoteInject.OnLocalCursorAt(
            100.0, 200.0, 5, 0, 1798020233000LL, 50005ULL, false, std::nullopt, "win-uuid", 0u, true);
        EXPECT_EQ(winSmRemoteInject.LastLocalPhysicalInputMs(), 50005LL);

        // P1-3 回归：曾反推过一次 auto_pool_keep_focus 后，经 return_topology_invalid 退回 Locked，新一轮 Locked 仍可保护焦点
        SoftKvm::SoftKvmStateMachine winSmCycle;
        winSmCycle.Configure(cfg, "win-uuid", "windows");
        winSmCycle.UpdateContext(true, winTopo, macTopo, layout);
        winSmCycle.RecordLocalPhysicalInput(60000);
        auto macAuto1 = SoftKvm::MakeCrossingModeSyncMessage(
            91u, true, false, 60010, "auto_pool",
            PeerProtocol::kKvmSymmetricProtocolVersion,
            "mac-uuid", "mac-uuid", "mac-uuid");
        auto keep1 = winSmCycle.OnRemoteControlSync(macAuto1, 60100ULL);
        EXPECT_EQ(winSmCycle.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(keep1.sendControlSync.has_value());
        EXPECT_EQ(keep1.sendControlSync->reason, std::string("auto_pool_keep_focus"));
        // 跨出到 Mac 后收到缺失目标屏的 CrossLeave -> return_topology_invalid 退回 Locked
        auto macAutoForce = SoftKvm::MakeCrossingModeSyncMessage(
            92u, true, false, 60200, "toggle_on",
            PeerProtocol::kKvmSymmetricProtocolVersion,
            "mac-uuid", "mac-uuid", "mac-uuid");
        (void)winSmCycle.OnRemoteControlSync(macAutoForce, 60200ULL);
        EXPECT_EQ(winSmCycle.State(), SoftKvm::KvmState::PooledRemoteFocus);
        SoftKvm::KvmCrossLeaveMessage badReturn{};
        badReturn.sessionId = 92u;
        badReturn.returnDisplayKey = "missing-display-key";
        badReturn.returnX = 100.0;
        badReturn.returnY = 100.0;
        badReturn.reason = "edge_return";
        // 清空本机显示拓扑以触发 return_topology_invalid 退回 Locked，随后恢复拓扑并验证新一轮 Locked 保护生效
        PeerProtocol::PeerHostTopology emptyWinTopo = winTopo;
        emptyWinTopo.activeDisplayCount = 0;
        emptyWinTopo.displays.clear();
        winSmCycle.UpdateContext(true, emptyWinTopo, macTopo, layout);
        (void)winSmCycle.OnRemoteCrossLeave(badReturn, 60300ULL);
        EXPECT_EQ(winSmCycle.State(), SoftKvm::KvmState::Locked);
        winSmCycle.UpdateContext(true, winTopo, macTopo, layout);
        winSmCycle.RecordLocalPhysicalInput(61000);
        auto macAuto2 = SoftKvm::MakeCrossingModeSyncMessage(
            93u, true, false, 61010, "auto_pool",
            PeerProtocol::kKvmSymmetricProtocolVersion,
            "mac-uuid", "mac-uuid", "mac-uuid");
        auto keep2 = winSmCycle.OnRemoteControlSync(macAuto2, 61100ULL);
        EXPECT_EQ(winSmCycle.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(keep2.sendControlSync.has_value());
        EXPECT_EQ(keep2.sendControlSync->reason, std::string("auto_pool_keep_focus"));

        auto peerKeepFocusMsg = SoftKvm::MakeCrossingModeSyncMessage(
            91u, true, false, 100001, "auto_pool_keep_focus",
            PeerProtocol::kKvmSymmetricProtocolVersion,
            "mac-uuid", "mac-uuid", "mac-uuid");
        auto acceptKeepFx = winSm3.OnRemoteControlSync(peerKeepFocusMsg, 41000ULL);
        EXPECT_EQ(winSm3.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_EQ(winSm3.ActiveFocusHostId(), std::string("mac-uuid"));
        EXPECT_TRUE(acceptKeepFx.hideAndParkLocalCursor.value_or(false));
        EXPECT_TRUE(!acceptKeepFx.sendControlSync.has_value());
    }

    // 81. M5-W1: auto_pool 防抢焦点边界豁免（0 活跃屏无头 / 显式 toggle_on / 锁屏与安全桌面 / 超出保护窗）
    void TestAutoPoolFocusGuardExemptions()
    {
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-disp-1"; macDisp.name = "Mac";
        macDisp.boundsX = 0; macDisp.boundsY = 0; macDisp.boundsW = 2560; macDisp.boundsH = 1440;
        macDisp.isPrimary = true; macDisp.isActive = true;
        macDisp.orientedWidthMm = 597.0; macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-disp-1"; winDisp.name = "Win";
        winDisp.boundsX = 0; winDisp.boundsY = 0; winDisp.boundsW = 2560; winDisp.boundsH = 1440;
        winDisp.isPrimary = true; winDisp.isActive = true;
        winDisp.orientedWidthMm = 597.0; winDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-uuid"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1; macTopo.displays = { macDisp };
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-uuid"; winTopo.os = "windows"; winTopo.activeDisplayCount = 1; winTopo.displays = { winDisp };
        PeerProtocol::PeerHostTopology headlessWinTopo{};
        headlessWinTopo.hostId = "win-uuid"; headlessWinTopo.os = "windows"; headlessWinTopo.activeDisplayCount = 0;

        auto layout = PeerLayout::MakeDefaultLayout("mac-uuid", macDisp, "win-uuid", winDisp, 1000);
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;

        auto makePeerAutoPool = [](int64_t epochMs, std::string reason = "auto_pool") {
            return SoftKvm::MakeCrossingModeSyncMessage(
                100u, true, false, epochMs, std::move(reason),
                PeerProtocol::kKvmSymmetricProtocolVersion,
                "mac-uuid", "mac-uuid", "mac-uuid");
        };

        // 1) 0 活跃本机屏无头状态：即使近期有本地物理输入也不拦截，正常进入 PooledRemoteFocus
        {
            SoftKvm::SoftKvmStateMachine winSm;
            winSm.Configure(cfg, "win-uuid", "windows");
            winSm.UpdateContext(true, headlessWinTopo, macTopo, layout);
            winSm.RecordLocalPhysicalInput(50000);

            auto fx = winSm.OnRemoteControlSync(makePeerAutoPool(50500), 50500ULL);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_EQ(winSm.ActiveFocusHostId(), std::string("mac-uuid"));
            EXPECT_TRUE(!fx.sendControlSync.has_value());
        }

        // 2) 显式 toggle_on（即使处于活跃输入保护窗内）：绝不拦截，正常进入 PooledRemoteFocus
        {
            SoftKvm::SoftKvmStateMachine winSm;
            winSm.Configure(cfg, "win-uuid", "windows");
            winSm.UpdateContext(true, winTopo, macTopo, layout);
            winSm.RecordLocalPhysicalInput(60000);

            auto fx = winSm.OnRemoteControlSync(makePeerAutoPool(60500, "toggle_on"), 60500ULL);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_EQ(winSm.ActiveFocusHostId(), std::string("mac-uuid"));
            EXPECT_TRUE(!fx.sendControlSync.has_value());
        }

        // 3) 锁屏状态 SetSessionSecurityState(true, false)：不触发反推进入 PooledLocalFocus
        {
            SoftKvm::SoftKvmStateMachine winSm;
            winSm.Configure(cfg, "win-uuid", "windows");
            winSm.UpdateContext(true, winTopo, macTopo, layout);
            winSm.RecordLocalPhysicalInput(70000);
            winSm.SetSessionSecurityState(/*sessionLocked=*/true, /*secureInputOrDesktopActive=*/false);

            auto fx = winSm.OnRemoteControlSync(makePeerAutoPool(70500), 70500ULL);
            EXPECT_TRUE(winSm.State() != SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_TRUE(!fx.sendControlSync.has_value());
        }

        // 4) 安全桌面/Winlogon 状态 SetSessionSecurityState(false, true)：不触发反推进入 PooledLocalFocus
        {
            SoftKvm::SoftKvmStateMachine winSm;
            winSm.Configure(cfg, "win-uuid", "windows");
            winSm.UpdateContext(true, winTopo, macTopo, layout);
            winSm.RecordLocalPhysicalInput(80000);
            winSm.SetSessionSecurityState(/*sessionLocked=*/false, /*secureInputOrDesktopActive=*/true);

            auto fx = winSm.OnRemoteControlSync(makePeerAutoPool(80500), 80500ULL);
            EXPECT_TRUE(winSm.State() != SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_TRUE(!fx.sendControlSync.has_value());
        }

        // 5) 超出 5000ms 本地输入保护窗（5001ms 后）：不再拦截，正常进入 PooledRemoteFocus
        {
            SoftKvm::SoftKvmStateMachine winSm;
            winSm.Configure(cfg, "win-uuid", "windows");
            winSm.UpdateContext(true, winTopo, macTopo, layout);
            winSm.RecordLocalPhysicalInput(90000);

            auto fx = winSm.OnRemoteControlSync(makePeerAutoPool(95001), 95001ULL);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_TRUE(!fx.sendControlSync.has_value());
        }
    }

    void TestRemoteBrightnessHotkeyMatcher()
    {
        // 1. Disabled matcher never intercepts default or custom bindings
        {
            SoftKvm::BrightnessHotkeyMatcher m{};
            m.enabled = false;
            m.defaultF14F15 = true;
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, SoftKvm::kVkF14, 0u), 0);
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, SoftKvm::kVkF15, 0u), 0);
            m.upVk = 'U';
            m.upMods = SoftKvm::kTriggerModCtrl | SoftKvm::kTriggerModAlt;
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, 'U', m.upMods), 0);
        }

        // 2. Enabled with no custom bindings + defaultF14F15=true matches bare F14 (-1) / F15 (+1)
        {
            SoftKvm::BrightnessHotkeyMatcher m{};
            m.enabled = true;
            m.defaultF14F15 = true;
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, SoftKvm::kVkF14, 0u), -1);
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, SoftKvm::kVkF15, 0u), 1);
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, 0u, 0u), 0);
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, 'A', 0u), 0);

            // Strict modifier matching: Ctrl+F14 / Alt+F15 / Shift+F14 / Win+F15 MUST NOT match bare F14/F15
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, SoftKvm::kVkF14, SoftKvm::kTriggerModCtrl), 0);
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, SoftKvm::kVkF15, SoftKvm::kTriggerModAlt), 0);
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, SoftKvm::kVkF14, SoftKvm::kTriggerModShift), 0);
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, SoftKvm::kVkF15, SoftKvm::kTriggerModWin), 0);

            // High garbage bits outside kTriggerModMask are masked off cleanly
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, SoftKvm::kVkF15, 0xFFFF0000u), 1);
        }

        // 3. Enabled with defaultF14F15=false and no custom bindings intercepts nothing
        {
            SoftKvm::BrightnessHotkeyMatcher m{};
            m.enabled = true;
            m.defaultF14F15 = false;
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, SoftKvm::kVkF14, 0u), 0);
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, SoftKvm::kVkF15, 0u), 0);
        }

        // 4. Custom hotkeys take precedence over default F14/F15 with strict modifier equality
        {
            SoftKvm::BrightnessHotkeyMatcher m{};
            m.enabled = true;
            m.defaultF14F15 = true;
            m.upVk = 0x26u; // VK_UP
            m.upMods = SoftKvm::kTriggerModCtrl | SoftKvm::kTriggerModAlt;
            m.downVk = 0x28u; // VK_DOWN
            m.downMods = SoftKvm::kTriggerModCtrl | SoftKvm::kTriggerModAlt;

            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, 0x26u, SoftKvm::kTriggerModCtrl | SoftKvm::kTriggerModAlt), 1);
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, 0x28u, SoftKvm::kTriggerModCtrl | SoftKvm::kTriggerModAlt), -1);

            // Extra or missing modifier must NOT match
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, 0x26u, SoftKvm::kTriggerModCtrl), 0);
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, 0x26u, SoftKvm::kTriggerModCtrl | SoftKvm::kTriggerModAlt | SoftKvm::kTriggerModShift), 0);
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, 0x28u, 0u), 0);

            // Bare F14/F15 no longer intercepted once custom hotkeys are configured
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, SoftKvm::kVkF14, 0u), 0);
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, SoftKvm::kVkF15, 0u), 0);
        }

        // 5. Partial custom hotkey (only up configured) still disables default F14/F15 fallback
        {
            SoftKvm::BrightnessHotkeyMatcher m{};
            m.enabled = true;
            m.defaultF14F15 = true;
            m.upVk = 0x7Bu; // VK_F12
            m.upMods = SoftKvm::kTriggerModAlt;

            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, 0x7Bu, SoftKvm::kTriggerModAlt), 1);
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, 0x7Bu, 0u), 0);
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, SoftKvm::kVkF14, 0u), 0);
            EXPECT_EQ(SoftKvm::MatchRemoteBrightnessHotkey(m, SoftKvm::kVkF15, 0u), 0);
        }
    }

    // 85. Mission 3: RemoteVolumeKeyTracker 跨屏防黑洞纯状态机测试（0xAD/0xAE/0xAF、Mute 连发抑制、修饰键放行与孤儿 KeyUp 消费）
    void TestRemoteVolumeKeyTrackerStateMachine()
    {
        RemoteVolumeKeyTracker tracker;

        // 1. 非音量键一律不拦截
        {
            auto const dDown = tracker.DecideInRemoteFocus(0x41u, true, 0u, true);
            EXPECT_TRUE(!dDown.consume && !dDown.action.has_value());
            auto const dUp = tracker.DecideInRemoteFocus(0x41u, false, 0u, true);
            EXPECT_TRUE(!dUp.consume && !dUp.action.has_value());
            auto const dF15 = tracker.DecideInRemoteFocus(SoftKvm::kVkF15, true, 0u, true);
            EXPECT_TRUE(!dF15.consume && !dF15.action.has_value());
        }

        // 2. captureEnabled == false 时不拦截
        {
            auto const d = tracker.DecideInRemoteFocus(kVkVolumeUp, true, 0u, false);
            EXPECT_TRUE(!d.consume && !d.action.has_value());
            EXPECT_TRUE(!tracker.AnySwallowedDown());
        }

        // 3. 带 Ctrl / Alt / Shift / Win 修饰键时不拦截
        for (uint32_t mod : { SoftKvm::kTriggerModCtrl, SoftKvm::kTriggerModAlt,
                              SoftKvm::kTriggerModShift, SoftKvm::kTriggerModWin })
        {
            auto const d = tracker.DecideInRemoteFocus(kVkVolumeUp, true, mod, true);
            EXPECT_TRUE(!d.consume && !d.action.has_value());
            EXPECT_TRUE(!tracker.AnySwallowedDown());
        }

        // 4. Volume Up / Down 首次 KeyDown、长按 Repeat 放行、配对 KeyUp 静默消费
        {
            auto const d1 = tracker.DecideInRemoteFocus(kVkVolumeUp, true, 0u, true);
            EXPECT_TRUE(d1.consume && d1.action.has_value());
            EXPECT_EQ(d1.action->key, VolumeKey::Up);
            EXPECT_TRUE(!d1.action->repeat);
            EXPECT_TRUE(tracker.IsSwallowedDown(VolumeKey::Up));

            auto const dRep = tracker.DecideInRemoteFocus(kVkVolumeUp, true, 0u, true);
            EXPECT_TRUE(dRep.consume && dRep.action.has_value());
            EXPECT_EQ(dRep.action->key, VolumeKey::Up);
            EXPECT_TRUE(dRep.action->repeat);

            auto const dUp = tracker.DecideInRemoteFocus(kVkVolumeUp, false, 0u, true);
            EXPECT_TRUE(dUp.consume && !dUp.action.has_value());
            EXPECT_TRUE(!tracker.IsSwallowedDown(VolumeKey::Up));

            // 未配对的多余 KeyUp 不消费
            auto const dExtraUp = tracker.DecideInRemoteFocus(kVkVolumeUp, false, 0u, true);
            EXPECT_TRUE(!dExtraUp.consume && !dExtraUp.action.has_value());
        }
        {
            auto const d1 = tracker.DecideInRemoteFocus(kVkVolumeDown, true, 0u, true);
            EXPECT_TRUE(d1.consume && d1.action.has_value());
            EXPECT_EQ(d1.action->key, VolumeKey::Down);
            EXPECT_TRUE(!d1.action->repeat);

            auto const dRep = tracker.DecideInRemoteFocus(kVkVolumeDown, true, 0u, true);
            EXPECT_TRUE(dRep.consume && dRep.action.has_value());
            EXPECT_EQ(dRep.action->key, VolumeKey::Down);
            EXPECT_TRUE(dRep.action->repeat);

            auto const dUp = tracker.DecideInRemoteFocus(kVkVolumeDown, false, 0u, true);
            EXPECT_TRUE(dUp.consume && !dUp.action.has_value());
        }

        // 5. Volume Mute (0xAD) 首次触发，长按 repeat 吞掉但抑制重复动作，松开后下次可重新触发
        {
            auto const m1 = tracker.DecideInRemoteFocus(kVkVolumeMute, true, 0u, true);
            EXPECT_TRUE(m1.consume && m1.action.has_value());
            EXPECT_EQ(m1.action->key, VolumeKey::Mute);
            EXPECT_TRUE(!m1.action->repeat);

            auto const mRep = tracker.DecideInRemoteFocus(kVkVolumeMute, true, 0u, true);
            EXPECT_TRUE(mRep.consume && !mRep.action.has_value());

            auto const mUp = tracker.DecideInRemoteFocus(kVkVolumeMute, false, 0u, true);
            EXPECT_TRUE(mUp.consume && !mUp.action.has_value());

            auto const m2 = tracker.DecideInRemoteFocus(kVkVolumeMute, true, 0u, true);
            EXPECT_TRUE(m2.consume && m2.action.has_value());
            EXPECT_EQ(m2.action->key, VolumeKey::Mute);
            EXPECT_TRUE(!m2.action->repeat);
            (void)tracker.DecideInRemoteFocus(kVkVolumeMute, false, 0u, true);
        }

        // 6. 跨屏按住后切回 PooledLocalFocus：孤儿 KeyUp 静默消费防泄漏给系统
        {
            auto const downRemote = tracker.DecideInRemoteFocus(kVkVolumeUp, true, 0u, true);
            EXPECT_TRUE(downRemote.consume && downRemote.action.has_value());
            EXPECT_TRUE(tracker.IsSwallowedDown(VolumeKey::Up));

            // KeyDown 不应被 ConsumeOrphanKeyUp 消费
            EXPECT_TRUE(!tracker.ConsumeOrphanKeyUp(kVkVolumeUp, true));
            EXPECT_TRUE(tracker.IsSwallowedDown(VolumeKey::Up));

            // 切回本机后收到孤儿 KeyUp：消费并清除标记
            EXPECT_TRUE(tracker.ConsumeOrphanKeyUp(kVkVolumeUp, false));
            EXPECT_TRUE(!tracker.IsSwallowedDown(VolumeKey::Up));

            // 二次 KeyUp 不再误消费
            EXPECT_TRUE(!tracker.ConsumeOrphanKeyUp(kVkVolumeUp, false));
        }

        // 7. Reset 清空全部按住状态
        {
            (void)tracker.DecideInRemoteFocus(kVkVolumeDown, true, 0u, true);
            (void)tracker.DecideInRemoteFocus(kVkVolumeMute, true, 0u, true);
            EXPECT_TRUE(tracker.AnySwallowedDown());
            tracker.Reset();
            EXPECT_TRUE(!tracker.AnySwallowedDown());
            EXPECT_TRUE(!tracker.ConsumeOrphanKeyUp(kVkVolumeDown, false));
            EXPECT_TRUE(!tracker.ConsumeOrphanKeyUp(kVkVolumeMute, false));
        }
    }

    // 84. M5: ComputeSafeParkPointForMonitorRects 右下外围安全内区停泊（1080p/4K、侧边/顶部宽任务栏、负坐标副屏、窄屏折半退让）
    void TestComputeSafeParkPointForMonitorRects()
    {
        // 1) 1080p 标准底部任务栏
        {
            auto const pt = SoftKvm::ComputeSafeParkPointForMonitorRects(
                0, 0, 1920, 1040,
                0, 0, 1920, 1080);
            EXPECT_EQ(pt.x, 1663);
            EXPECT_EQ(pt.y, 783);
            EXPECT_TRUE(pt.x >= 256 && pt.x <= 1920 - 1 - 256);
            EXPECT_TRUE(pt.y >= 256 && pt.y <= 1080 - 1 - 256);
        }

        // 2) 4K 标准底部任务栏
        {
            auto const pt = SoftKvm::ComputeSafeParkPointForMonitorRects(
                0, 0, 3840, 2100,
                0, 0, 3840, 2160);
            EXPECT_EQ(pt.x, 3583);
            EXPECT_EQ(pt.y, 1843);
            EXPECT_TRUE(pt.x >= 256 && pt.x <= 3840 - 1 - 256);
            EXPECT_TRUE(pt.y >= 256 && pt.y <= 2160 - 1 - 256);
        }

        // 3) 左侧宽任务栏与顶部宽任务栏
        {
            auto const leftBar = SoftKvm::ComputeSafeParkPointForMonitorRects(
                400, 0, 1920, 1080,
                0, 0, 1920, 1080);
            EXPECT_EQ(leftBar.x, 1663);
            EXPECT_EQ(leftBar.y, 823);
            EXPECT_TRUE(leftBar.x >= 256 && leftBar.x <= 1920 - 1 - 256);

            auto const topBar = SoftKvm::ComputeSafeParkPointForMonitorRects(
                0, 200, 1920, 1080,
                0, 0, 1920, 1080);
            EXPECT_EQ(topBar.x, 1663);
            EXPECT_EQ(topBar.y, 823);
            EXPECT_TRUE(topBar.y >= 256 && topBar.y <= 1080 - 1 - 256);

            // 极端宽侧边栏下仍钳制于 monitorRect 内区边距 256px
            auto const extremeBar = SoftKvm::ComputeSafeParkPointForMonitorRects(
                1700, 0, 1920, 1080,
                0, 0, 1920, 1080);
            EXPECT_EQ(extremeBar.x, 1663);
            EXPECT_EQ(extremeBar.y, 823);
        }

        // 4) 负坐标左侧副屏 [-2560, 0) x [0, 1440)
        {
            auto const neg = SoftKvm::ComputeSafeParkPointForMonitorRects(
                -2560, 0, 0, 1400,
                -2560, 0, 0, 1440);
            EXPECT_EQ(neg.x, -257);
            EXPECT_EQ(neg.y, 1143);
            EXPECT_TRUE(neg.x >= -2560 + 256 && neg.x <= 0 - 1 - 256);
            EXPECT_TRUE(neg.y >= 256 && neg.y <= 1440 - 1 - 256);
        }

        // 5) 320x240 超窄屏：自动折半边距不越界
        {
            auto const tiny = SoftKvm::ComputeSafeParkPointForMonitorRects(
                0, 0, 320, 240,
                0, 0, 320, 240);
            EXPECT_EQ(tiny.x, 160);
            EXPECT_EQ(tiny.y, 120);
            EXPECT_TRUE(tiny.x >= 0 && tiny.x < 320);
            EXPECT_TRUE(tiny.y >= 0 && tiny.y < 240);
        }
    }

    // 85. M5: ParkSnapFilter 4K 高速甩鼠加减速序列（含 >128px 与 420px）零丢帧、零反向跳变
    void TestParkSnapFilter4KFastFlickNoReverseJump()
    {
        SoftKvm::ParkSnapFilter filter;
        int32_t const anchorX = 1920;
        int32_t const anchorY = 1040;
        filter.Arm(true, 2, 700);
        filter.MarkParked();
        EXPECT_TRUE(!filter.awaitingParkSnap);

        std::pair<int32_t, int32_t> const flickSeq[] = {
            { 90, -20 },
            { 240, -60 },
            { 420, -110 },
            { 180, -45 },
            { 55, -12 },
            { 10, -2 },
        };
        for (auto const& expected : flickSeq)
        {
            auto const d = filter.ComputeDelta(
                anchorX + expected.first,
                anchorY + expected.second,
                anchorX,
                anchorY,
                SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
                SoftKvm::ParkSnapFilter::kDefaultRearmDist,
                /*cursorStationary=*/true);
            EXPECT_EQ(d.first, expected.first);
            EXPECT_EQ(d.second, expected.second);
            EXPECT_TRUE(!filter.awaitingParkSnap);
        }

        // cursorStationary == true 时超过 rearmDist (800) 的极端离群伪帧单帧丢弃且绝不重入 awaitingParkSnap
        auto const outlier = filter.ComputeDelta(
            anchorX + 950,
            anchorY - 10,
            anchorX,
            anchorY,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(outlier.first, 0);
        EXPECT_EQ(outlier.second, 0);
        EXPECT_TRUE(!filter.awaitingParkSnap);

        // 紧随其后的正常减速帧依然 1:1 精准输出，绝不被污染
        auto const afterOutlier = filter.ComputeDelta(
            anchorX + 120,
            anchorY - 30,
            anchorX,
            anchorY,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(afterOutlier.first, 120);
        EXPECT_EQ(afterOutlier.second, -30);
        EXPECT_TRUE(!filter.awaitingParkSnap);
    }

    // 86. M5: ParkSnapFilter cursorStationary=true 预停泊减速绝不产生速度差倒跳，落位首帧 <=256px 立即吸附
    void TestParkSnapFilterStationaryPreParkNoVelocityDiffReverse()
    {
        SoftKvm::ParkSnapFilter filter;
        int32_t const anchorX = 1920;
        int32_t const anchorY = 1040;
        filter.Arm(true, 2, 700);
        EXPECT_TRUE(filter.awaitingParkSnap);

        // parkWarp 落位前：内核光标静止在 (2, 700)，用户向下减速移动 (+60 -> +25 -> +8)
        auto const d1 = filter.ComputeDelta(
            2, 760, anchorX, anchorY,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(d1.first, 0);
        EXPECT_EQ(d1.second, 60);
        EXPECT_TRUE(filter.awaitingParkSnap);

        auto const d2 = filter.ComputeDelta(
            2, 725, anchorX, anchorY,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(d2.first, 0);
        EXPECT_EQ(d2.second, 25); // 必须保持正向 +25，绝非旧版 (725-760)=-35 反向倒跳！
        EXPECT_TRUE(filter.awaitingParkSnap);

        auto const d3 = filter.ComputeDelta(
            2, 708, anchorX, anchorY,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(d3.first, 0);
        EXPECT_EQ(d3.second, 8);
        EXPECT_TRUE(filter.awaitingParkSnap);

        // parkWarp 落位中心 (1920, 1040) 后首帧高速扫入 (-140, +15)（距中心 140px <= 256px）立即吸附
        auto const dLanded = filter.ComputeDelta(
            1780, 1055, anchorX, anchorY,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dLanded.first, -140);
        EXPECT_EQ(dLanded.second, 15);
        EXPECT_TRUE(!filter.awaitingParkSnap);

        auto const dNext = filter.ComputeDelta(
            1910, 1035, anchorX, anchorY,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dNext.first, -10);
        EXPECT_EQ(dNext.second, -5);
        EXPECT_TRUE(!filter.awaitingParkSnap);
    }

    // 87. M5: ParkSnapFilter 近中心初始点自适应收紧 effectiveSnapDist 至 32px，防止未落位前误吸附注入伪跳变
    void TestParkSnapFilterNearCenterInitialPointGuard()
    {
        SoftKvm::ParkSnapFilter filter;
        int32_t const anchorX = 1920;
        int32_t const anchorY = 1040;

        // 场景 A：初始点距锚点仅 60px (<= 64px)，effectiveSnapDist 收紧至 32px
        filter.Arm(true, 1860, 1020);
        auto const dPre = filter.ComputeDelta(
            1862, 1021, anchorX, anchorY,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dPre.first, 2);
        EXPECT_EQ(dPre.second, 1);
        EXPECT_TRUE(filter.awaitingParkSnap);

        // 真正落位到 <= 32px 内后正常退出 awaitingParkSnap
        auto const dSnap = filter.ComputeDelta(
            1924, 1038, anchorX, anchorY,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dSnap.first, 4);
        EXPECT_EQ(dSnap.second, -2);
        EXPECT_TRUE(!filter.awaitingParkSnap);

        // 场景 B：初始点距锚点 160px (> 64px)，effectiveSnapDist = min(256, max(32, 160/2)) = 80px
        filter.Arm(true, 1760, 1040);
        auto const dFar = filter.ComputeDelta(
            1810, 1040, anchorX, anchorY,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dFar.first, 50);
        EXPECT_EQ(dFar.second, 0);
        EXPECT_TRUE(filter.awaitingParkSnap);

        auto const dWithinHalf = filter.ComputeDelta(
            1840, 1040, anchorX, anchorY,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dWithinHalf.first, -80);
        EXPECT_EQ(dWithinHalf.second, 0);
        EXPECT_TRUE(!filter.awaitingParkSnap);
    }

    // 88. M5: ReturnWarpFence 生命周期、幂等/乱序 Ack 与 Reset 免疫 ABA 验证
    void TestReturnWarpFenceLifecycleAndOrdering()
    {
        SoftKvm::ReturnWarpFence fence;
        bool timedOut = false;
        EXPECT_TRUE(!fence.IsPending());
        EXPECT_EQ(fence.PendingSeq(), 0ULL);
        EXPECT_EQ(fence.AckedSeq(), 0ULL);
        EXPECT_TRUE(!fence.ShouldBlockHardwareMove(1000ULL, &timedOut));
        EXPECT_TRUE(!timedOut);

        uint64_t const seq1 = fence.Arm(1000ULL, 50ULL);
        EXPECT_EQ(seq1, 1ULL);
        EXPECT_TRUE(fence.IsPending());
        EXPECT_TRUE(fence.ShouldBlockHardwareMove(1000ULL, &timedOut));
        EXPECT_TRUE(!timedOut);
        EXPECT_TRUE(fence.ShouldBlockHardwareMove(1049ULL, &timedOut));
        EXPECT_TRUE(!timedOut);

        // 连续 Arm 两次：先 Ack(seq1) 仍拦截，Ack(seq2) 才放行
        uint64_t const seq2 = fence.Arm(1010ULL, 50ULL);
        EXPECT_EQ(seq2, 2ULL);
        fence.Ack(seq1);
        EXPECT_TRUE(fence.IsPending());
        EXPECT_TRUE(fence.ShouldBlockHardwareMove(1020ULL, &timedOut));
        fence.Ack(seq2);
        EXPECT_TRUE(!fence.IsPending());
        EXPECT_TRUE(!fence.ShouldBlockHardwareMove(1020ULL, &timedOut));

        // 乱序 Ack：先 Ack 较大序号直接追平，迟到旧 Ack 与 Ack(0) 均幂等无副作用
        uint64_t const seq3 = fence.Arm(1030ULL, 50ULL);
        uint64_t const seq4 = fence.Arm(1035ULL, 50ULL);
        EXPECT_EQ(seq3, 3ULL);
        EXPECT_EQ(seq4, 4ULL);
        fence.Ack(seq4);
        EXPECT_TRUE(!fence.IsPending());
        fence.Ack(seq3);
        fence.Ack(0ULL);
        EXPECT_EQ(fence.AckedSeq(), 4ULL);
        EXPECT_TRUE(!fence.ShouldBlockHardwareMove(1040ULL, &timedOut));

        // Reset 推进 acked 追平 pending（永不回退 pending），免疫 ABA 与迟到旧 Ack
        uint64_t const seq5 = fence.Arm(1100ULL, 50ULL);
        EXPECT_EQ(seq5, 5ULL);
        fence.Reset();
        EXPECT_TRUE(!fence.IsPending());
        EXPECT_EQ(fence.PendingSeq(), 5ULL);
        EXPECT_EQ(fence.AckedSeq(), 5ULL);

        uint64_t const seq6 = fence.Arm(1110ULL, 50ULL);
        EXPECT_EQ(seq6, 6ULL);
        fence.Ack(seq5); // 迟到旧 Ack(5) 绝不误解防 seq6
        EXPECT_TRUE(fence.IsPending());
        EXPECT_TRUE(fence.ShouldBlockHardwareMove(1120ULL, &timedOut));
        fence.Ack(seq6);
        EXPECT_TRUE(!fence.IsPending());

        // 冷启动归零
        fence.ResetAllForColdStart();
        EXPECT_EQ(fence.PendingSeq(), 0ULL);
        EXPECT_EQ(fence.AckedSeq(), 0ULL);
        EXPECT_TRUE(!fence.IsPending());
    }

    // 89. M5: ReturnWarpFence 50ms 超时自动自愈（49ms 拦截、50ms 自愈推平 AckedSeq、51ms 放行）
    void TestReturnWarpFenceTimeoutAutoHeal()
    {
        SoftKvm::ReturnWarpFence fence;
        uint64_t const seq = fence.Arm(2000ULL, 50ULL);
        EXPECT_EQ(seq, 1ULL);

        bool timedOut = false;
        EXPECT_TRUE(fence.ShouldBlockHardwareMove(2049ULL, &timedOut));
        EXPECT_TRUE(!timedOut);
        EXPECT_TRUE(fence.IsPending());
        EXPECT_EQ(fence.AckedSeq(), 0ULL);

        EXPECT_TRUE(!fence.ShouldBlockHardwareMove(2050ULL, &timedOut));
        EXPECT_TRUE(timedOut);
        EXPECT_TRUE(!fence.IsPending());
        EXPECT_EQ(fence.AckedSeq(), fence.PendingSeq());

        EXPECT_TRUE(!fence.ShouldBlockHardwareMove(2051ULL, &timedOut));
        EXPECT_TRUE(!timedOut);
    }

    // 90. M5: ReturnWarpFence 3 线程并发高频 Arm/Reset、Ack 与 10,000 次 ShouldBlockHardwareMove 压力测试
    void TestReturnWarpFenceConcurrentStress()
    {
        SoftKvm::ReturnWarpFence fence;
        std::atomic<uint64_t> latestArmedSeq{ 0ULL };
        std::atomic<bool> producerDone{ false };
        std::atomic<uint64_t> blockedCount{ 0ULL };
        std::atomic<uint64_t> autoHealedCount{ 0ULL };

        std::thread ctrlThread([&]() {
            uint64_t ts = 10000ULL;
            for (int i = 0; i < 2000; ++i)
            {
                ts += 1ULL;
                uint64_t const seq = fence.Arm(ts, 50ULL);
                latestArmedSeq.store(seq, std::memory_order_release);
                if ((i % 7) == 0)
                {
                    fence.Reset();
                }
            }
            producerDone.store(true, std::memory_order_release);
        });

        std::thread injectThread([&]() {
            while (!producerDone.load(std::memory_order_acquire))
            {
                uint64_t const seq = latestArmedSeq.load(std::memory_order_acquire);
                if (seq != 0ULL)
                {
                    fence.Ack(seq);
                }
            }
            uint64_t const finalSeq = latestArmedSeq.load(std::memory_order_acquire);
            if (finalSeq != 0ULL)
            {
                fence.Ack(finalSeq);
            }
        });

        std::thread hookThread([&]() {
            uint64_t ts = 10000ULL;
            for (int i = 0; i < 10000; ++i)
            {
                if ((i % 5) == 0)
                {
                    ts += 1ULL;
                }
                bool timedOut = false;
                if (fence.ShouldBlockHardwareMove(ts, &timedOut))
                {
                    blockedCount.fetch_add(1ULL, std::memory_order_relaxed);
                }
                if (timedOut)
                {
                    autoHealedCount.fetch_add(1ULL, std::memory_order_relaxed);
                }
            }
        });

        ctrlThread.join();
        injectThread.join();
        hookThread.join();

        EXPECT_TRUE(fence.PendingSeq() >= 2000ULL);
        EXPECT_EQ(fence.AckedSeq(), fence.PendingSeq());
        EXPECT_TRUE(!fence.IsPending());
        EXPECT_TRUE(!fence.ShouldBlockHardwareMove(20000ULL));
        (void)blockedCount.load(std::memory_order_relaxed);
        (void)autoHealedCount.load(std::memory_order_relaxed);
    }

    // 91. M5: RemoteInjectQueue 覆盖合并继承最大 returnWarpSeq + PurgeStaleSessionOps 返回被清最大 returnWarpSeq 且保留 sid==0 释放事件
    void TestRemoteInjectQueueReturnWarpSeqCoalescingAndPurge()
    {
        SoftKvm::RemoteInjectQueue q;

        // 场景 A：新会话 WarpAbsolute (returnWarpSeq=0) 覆盖旧 sid==0 WarpAbsolute (returnWarpSeq=7) 时必须继承 7
        SoftKvm::PendingInjectOp oldWarp{};
        oldWarp.kind = SoftKvm::PendingInjectKind::WarpAbsolute;
        oldWarp.sessionId = 0u;
        oldWarp.x = 960;
        oldWarp.y = 520;
        oldWarp.returnWarpSeq = 7ULL;
        q.Enqueue(oldWarp);

        SoftKvm::PendingInjectOp newWarp{};
        newWarp.kind = SoftKvm::PendingInjectKind::WarpAbsolute;
        newWarp.sessionId = 15u;
        newWarp.x = 6;
        newWarp.y = 540;
        newWarp.returnWarpSeq = 0ULL;
        q.Enqueue(newWarp);

        auto opsA = q.DrainAll();
        EXPECT_EQ(opsA.size(), 1u);
        EXPECT_EQ(opsA[0].kind, SoftKvm::PendingInjectKind::WarpAbsolute);
        EXPECT_EQ(opsA[0].sessionId, 15u);
        EXPECT_EQ(opsA[0].x, 6);
        EXPECT_EQ(opsA[0].y, 540);
        EXPECT_EQ(opsA[0].returnWarpSeq, 7ULL);

        // 场景 B：同会话连续两次 WarpAbsolute 覆盖合并时取较大 returnWarpSeq
        SoftKvm::PendingInjectOp sameSid1{};
        sameSid1.kind = SoftKvm::PendingInjectKind::WarpAbsolute;
        sameSid1.sessionId = 15u;
        sameSid1.x = 100;
        sameSid1.y = 200;
        sameSid1.returnWarpSeq = 10ULL;
        q.Enqueue(sameSid1);

        SoftKvm::PendingInjectOp sameSid2{};
        sameSid2.kind = SoftKvm::PendingInjectKind::WarpAbsolute;
        sameSid2.sessionId = 15u;
        sameSid2.x = 300;
        sameSid2.y = 400;
        sameSid2.returnWarpSeq = 8ULL;
        q.Enqueue(sameSid2);

        auto opsB = q.DrainAll();
        EXPECT_EQ(opsB.size(), 1u);
        EXPECT_EQ(opsB[0].x, 300);
        EXPECT_EQ(opsB[0].y, 400);
        EXPECT_EQ(opsB[0].returnWarpSeq, 10ULL);

        // 场景 C：PurgeStaleSessionOps 返回被清除项的最大 returnWarpSeq，同时严格保留 sid==0 的 LeftUp / KeyUp
        SoftKvm::PendingInjectOp staleWarp{};
        staleWarp.kind = SoftKvm::PendingInjectKind::WarpAbsolute;
        staleWarp.sessionId = 11u;
        staleWarp.x = 12;
        staleWarp.y = 34;
        staleWarp.returnWarpSeq = 9ULL;
        q.Enqueue(staleWarp);

        q.Enqueue({ SoftKvm::PendingInjectKind::MouseButton, false, false, static_cast<uint16_t>(SoftKvm::MouseButtonCode::Left), 0u, 0, 0 });
        q.Enqueue({ SoftKvm::PendingInjectKind::KeyHid, false, false, 0x00E3u, 0u, 0, 0 });

        uint64_t const purgedSeqC = q.PurgeStaleSessionOps(12u);
        EXPECT_EQ(purgedSeqC, 9ULL);

        auto opsC = q.DrainAll();
        EXPECT_EQ(opsC.size(), 2u);
        EXPECT_EQ(opsC[0].kind, SoftKvm::PendingInjectKind::MouseButton);
        EXPECT_EQ(opsC[0].sessionId, 0u);
        EXPECT_EQ(opsC[1].kind, SoftKvm::PendingInjectKind::KeyHid);
        EXPECT_EQ(opsC[1].sessionId, 0u);

        // 场景 D：切入新会话时同时清除 sid==0 的旧 WarpAbsolute 并返回其最大 returnWarpSeq
        SoftKvm::PendingInjectOp zeroSidWarp{};
        zeroSidWarp.kind = SoftKvm::PendingInjectKind::WarpAbsolute;
        zeroSidWarp.sessionId = 0u;
        zeroSidWarp.x = 500;
        zeroSidWarp.y = 500;
        zeroSidWarp.returnWarpSeq = 14ULL;
        q.Enqueue(zeroSidWarp);
        EXPECT_EQ(q.PurgeStaleSessionOps(16u), 14ULL);
        EXPECT_TRUE(q.Empty());
    }

    // 92. M5-ServiceJump 根因 1：MouseMoveAbs (cursorStationary=false) 绝不调用 MarkParked()、绝不二次方爆炸
    void TestM5ServiceAbsMoveNeverMarksParkedOrExplodesQuadratically()
    {
        SoftKvm::ParkSnapFilter filter;
        int32_t const anchorX = 960;
        int32_t const anchorY = 520;

        // 场景 A：跨出点 (0, 690) -> parkWarp 瞬移落锚 (960, 520) -> 连续 5 帧未裁剪累积移动
        filter.Arm(true, 0, 690);
        EXPECT_TRUE(filter.awaitingParkSnap);

        auto const dParkJump = filter.ComputeDelta(
            960, 520, anchorX, anchorY,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/false);
        EXPECT_EQ(dParkJump.first, 0);
        EXPECT_EQ(dParkJump.second, 0);
        EXPECT_TRUE(filter.awaitingParkSnap); // 严禁 MarkParked()！
        EXPECT_EQ(filter.lastFilterReason, SoftKvm::ParkSnapFilterReason::AbsWarpJumpSuppressed);
        EXPECT_EQ(filter.lastHookX, 960);
        EXPECT_EQ(filter.lastHookY, 520);

        // 连续 5 帧自由光标累积移动：(970,520)->(985,520)->(1005,520)->(1030,520)->(1060,520)
        // 必须逐帧输出线性增量 10, 15, 20, 25, 30（总和 100px），绝非旧版 10+25+45+70+100 = 250px 二次方爆炸！
        struct AbsStep { int32_t x; int32_t y; int32_t expectDx; int32_t expectDy; };
        AbsStep const steps[] = {
            { 970, 520, 10, 0 },
            { 985, 520, 15, 0 },
            { 1005, 520, 20, 0 },
            { 1030, 520, 25, 0 },
            { 1060, 520, 30, 0 },
        };
        int32_t totalDx = 0;
        for (auto const& s : steps)
        {
            auto const d = filter.ComputeDelta(
                s.x, s.y, anchorX, anchorY,
                SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
                SoftKvm::ParkSnapFilter::kDefaultRearmDist,
                /*cursorStationary=*/false);
            EXPECT_EQ(d.first, s.expectDx);
            EXPECT_EQ(d.second, s.expectDy);
            EXPECT_TRUE(filter.awaitingParkSnap);
            EXPECT_EQ(filter.lastFilterReason, SoftKvm::ParkSnapFilterReason::None);
            totalDx += d.first;
        }
        EXPECT_EQ(totalDx, 100);

        // 场景 B：1080p 顶底边跨出 ~520px parkWarp 跳变（> kDefaultAbsWarpJumpDist=256）必须抑制
        filter.Arm(true, 960, 2);
        auto const dTopJump = filter.ComputeDelta(
            960, 520, anchorX, anchorY,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/false);
        EXPECT_EQ(dTopJump.first, 0);
        EXPECT_EQ(dTopJump.second, 0);
        EXPECT_TRUE(filter.awaitingParkSnap);
        EXPECT_EQ(filter.lastFilterReason, SoftKvm::ParkSnapFilterReason::AbsWarpJumpSuppressed);

        // 场景 C：近中心 Toggle ON 短程 parkWarp（90px 一步跳入 anchor ± 32px）也必须抑制
        filter.Arm(true, 870, 520);
        auto const dShortAnchorJump = filter.ComputeDelta(
            960, 520, anchorX, anchorY,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/false);
        EXPECT_EQ(dShortAnchorJump.first, 0);
        EXPECT_EQ(dShortAnchorJump.second, 0);
        EXPECT_TRUE(filter.awaitingParkSnap);
        EXPECT_EQ(filter.lastFilterReason, SoftKvm::ParkSnapFilterReason::AbsWarpJumpSuppressed);
        EXPECT_EQ(filter.lastHookX, 960);
        EXPECT_EQ(filter.lastHookY, 520);

        // 场景 D：无基线首帧 MouseMoveAbs 返回 (0,0) 并标记 AbsBaselineInit
        filter.MarkParked();
        EXPECT_TRUE(!filter.awaitingParkSnap);
        auto const dReenterAbs = filter.ComputeDelta(
            965, 525, anchorX, anchorY,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/false);
        EXPECT_EQ(dReenterAbs.first, 0);
        EXPECT_EQ(dReenterAbs.second, 0);
        EXPECT_TRUE(filter.awaitingParkSnap);
        EXPECT_EQ(filter.lastFilterReason, SoftKvm::ParkSnapFilterReason::AbsBaselineInit);

        // 场景 E：服务 HookThread 切入 CrossedToPeer + 1x1 clip 后无缝切入 MouseMoveRel (cursorStationary=true)
        auto const dRelSnap = filter.ComputeDelta(
            968, 523, anchorX, anchorY,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dRelSnap.first, 8);
        EXPECT_EQ(dRelSnap.second, 3);
        EXPECT_TRUE(!filter.awaitingParkSnap);
    }

    // 93. M5-ServiceJump 根因 2：ParkWarpConfirmationGate 代际防串扰 + 静止预停泊尖峰绝不污染 lastHookX/Y
    void TestM5ParkWarpConfirmationGateEpochLifecycleAndPreParkSpikeBaseline()
    {
        SoftKvm::ParkWarpConfirmationGate gate;
        EXPECT_EQ(gate.ActiveEpoch(), 0ULL);

        uint64_t const ep1 = gate.BeginNewPark();
        EXPECT_EQ(ep1, 1ULL);
        uint64_t const ep2 = gate.BeginNewPark();
        EXPECT_EQ(ep2, 2ULL);

        // 旧跨出 Epoch #1 迟到的 InjectAck 在进入 Epoch #2 后必须被严格拒绝（零瞬时误确认窗口）
        auto const staleEval = gate.TryConfirmFromAck(ep1, true, 960, 520, 960, 520, 1'000'000LL);
        EXPECT_TRUE(!staleEval.epochMatched);
        EXPECT_TRUE(!staleEval.accepted);
        EXPECT_TRUE(!gate.ShouldMarkParkedOnRelMove(ep2, true, 2'000'000ULL));

        // cursorOk == false 被拒绝
        auto const noSampleEval = gate.TryConfirmFromAck(ep2, false, 960, 520, 960, 520, 1'000'000LL);
        EXPECT_TRUE(noSampleEval.epochMatched);
        EXPECT_TRUE(!noSampleEval.accepted);

        // 落点偏差 (5, 0) > 4px 被拒绝
        auto const farEval = gate.TryConfirmFromAck(ep2, true, 965, 520, 960, 520, 1'000'000LL);
        EXPECT_TRUE(farEval.epochMatched);
        EXPECT_TRUE(!farEval.accepted);
        EXPECT_EQ(farEval.maxErrorPx, 5);

        // 落点偏差 (-3, +4) <= 4px 成功确认
        auto const okEval = gate.TryConfirmFromAck(ep2, true, 957, 524, 960, 520, 1'000'000LL);
        EXPECT_TRUE(okEval.epochMatched);
        EXPECT_TRUE(okEval.accepted);
        EXPECT_EQ(okEval.maxErrorPx, 4);

        // 非微秒时标、早于确认时间戳或旧 epoch 均返回 false
        EXPECT_TRUE(!gate.ShouldMarkParkedOnRelMove(ep2, false, 1'000'500ULL));
        EXPECT_TRUE(!gate.ShouldMarkParkedOnRelMove(ep2, true, 999'999ULL));
        EXPECT_TRUE(!gate.ShouldMarkParkedOnRelMove(ep1, true, 1'000'500ULL));
        EXPECT_TRUE(!gate.ShouldMarkParkedOnRelMove(0ULL, true, 1'000'500ULL));

        // 达到/晚于确认时间戳的 MouseMoveRel 驱动 ParkSnapFilter::MarkParked()，高速首帧 >256px 精准无损
        EXPECT_TRUE(gate.ShouldMarkParkedOnRelMove(ep2, true, 1'000'000ULL));
        EXPECT_TRUE(gate.ShouldMarkParkedOnRelMove(ep2, true, 1'000'120ULL));

        SoftKvm::ParkSnapFilter fastFilter;
        fastFilter.Arm(true, 10, 520);
        EXPECT_TRUE(fastFilter.awaitingParkSnap);
        if (gate.ShouldMarkParkedOnRelMove(ep2, true, 1'000'120ULL))
        {
            fastFilter.MarkParked();
        }
        auto const fastFirst = fastFilter.ComputeDelta(
            960 + 380, 520 - 90, 960, 520,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(fastFirst.first, 380);
        EXPECT_EQ(fastFirst.second, -90);
        EXPECT_TRUE(!fastFilter.awaitingParkSnap);

        // Reset 推进代际失效旧确认；ResetAllForColdStart 完全归零
        gate.Reset();
        EXPECT_TRUE(gate.ActiveEpoch() > ep2);
        EXPECT_TRUE(!gate.ShouldMarkParkedOnRelMove(gate.ActiveEpoch(), true, 2'000'000ULL));
        gate.ResetAllForColdStart();
        EXPECT_EQ(gate.ActiveEpoch(), 0ULL);

        // 静止预停泊态遇到 +920px (>800) 尖峰：丢弃并返回 StationaryPreParkSpike，绝不污染 lastHookX/Y！
        SoftKvm::ParkSnapFilter spikeFilter;
        spikeFilter.Arm(true, 100, 500);
        auto const dSpike = spikeFilter.ComputeDelta(
            1020, 500, 1920, 1040,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dSpike.first, 0);
        EXPECT_EQ(dSpike.second, 0);
        EXPECT_TRUE(spikeFilter.awaitingParkSnap);
        EXPECT_EQ(spikeFilter.lastFilterReason, SoftKvm::ParkSnapFilterReason::StationaryPreParkSpike);
        EXPECT_EQ(spikeFilter.lastHookX, 100);
        EXPECT_EQ(spikeFilter.lastHookY, 500);

        // 下一帧 (+45, -10) 必须精准输出 (+45, -10)，零 -875px 反向猛拽！
        auto const dNext = spikeFilter.ComputeDelta(
            145, 490, 1920, 1040,
            SoftKvm::ParkSnapFilter::kDefaultMaxSnapDist,
            SoftKvm::ParkSnapFilter::kDefaultRearmDist,
            /*cursorStationary=*/true);
        EXPECT_EQ(dNext.first, 45);
        EXPECT_EQ(dNext.second, -10);
        EXPECT_TRUE(spikeFilter.awaitingParkSnap);
    }

    // 94. M5-ServiceJump 根因 3：返屏丢弃在途 MouseMoveRel 与落位前旧 MouseMoveAbs，完整保护 BounceGuard
    void TestM5RelayedReturnDropsInFlightRelAndPreWarpAbsPreservingBounceGuard()
    {
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-main";
        macDisp.isActive = true;
        macDisp.boundsX = 0.0;
        macDisp.boundsY = 0.0;
        macDisp.boundsW = 2560.0;
        macDisp.boundsH = 1440.0;
        macDisp.pixelWidth = 2560;
        macDisp.pixelHeight = 1440;
        macDisp.orientedWidthMm = 597.0;
        macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-portrait";
        winDisp.isActive = true;
        winDisp.boundsX = 0.0;
        winDisp.boundsY = 0.0;
        winDisp.boundsW = 2160.0;
        winDisp.boundsH = 3840.0;
        winDisp.pixelWidth = 2160;
        winDisp.pixelHeight = 3840;
        winDisp.orientedWidthMm = 336.0;
        winDisp.orientedHeightMm = 597.0;

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host";
        macTopo.os = "macos";
        macTopo.activeDisplayCount = 1;
        macTopo.displays = { macDisp };

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host";
        winTopo.os = "windows";
        winTopo.activeDisplayCount = 1;
        winTopo.displays = { winDisp };

        auto layout = PeerLayout::MakeDefaultLayout("mac-host", macDisp, "win-host", winDisp, 1000);

        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.role = SoftKvm::KvmRole::Controller;
        sm.Configure(cfg, "win-host", "windows");
        sm.UpdateContext(true, winTopo, macTopo, layout);
        (void)sm.ToggleCrossingMode(1000LL);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);

        // 先从左接缝跨出到 Mac，再由 Mac 通过 OnRemoteCrossEnter 返屏落点 (6, 1896)
        (void)sm.OnLocalCursorAt(20.0, 1896.0, -5, 0, 1010LL, 1010ULL);
        auto crossOutFx = sm.OnLocalCursorAt(0.0, 1896.0, -20, 0, 1020LL, 1020ULL, false, 1'020'000LL, "win-host", 0u);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_TRUE(crossOutFx.sendCrossEnter.has_value());

        SoftKvm::KvmCrossEnterMessage retMsg{};
        retMsg.sessionId = crossOutFx.sendCrossEnter->sessionId + 1u;
        retMsg.fromHostId = "mac-host";
        retMsg.targetDisplayKey = "win-portrait";
        retMsg.entryX = 6.0;
        retMsg.entryY = 1896.0;
        retMsg.tsMs = 1050LL;
        retMsg.unifiedTsUs = 1'050'000LL;
        retMsg.prevSessionId = crossOutFx.sendCrossEnter->sessionId;
        auto retFx = sm.OnRemoteCrossEnter(retMsg, 1050ULL, 300LL);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(retFx.warpLocalCursor.has_value());
        EXPECT_TRUE(sm.BounceGuard().active);
        EXPECT_TRUE(!sm.BounceGuard().spatialCleared);

        SoftKvm::ReturnWarpFence fence;
        SoftKvm::ReturnWarpTimestampGate tsGate;
        uint64_t const seq = fence.Arm(1050ULL);
        bool timedOut = false;

        // 围栏未 Ack 前：MouseMoveRel 与 MouseMoveAbs 均被拦截
        EXPECT_EQ(
            SoftKvm::EvaluateRelayedLocalMoveGate(false, true, true, 4'999'500ULL, 1051ULL, 4'999'600LL, fence, tsGate, &timedOut),
            SoftKvm::RelayedLocalMoveGateDecision::DropStaleRelInLocalState);
        EXPECT_EQ(
            SoftKvm::EvaluateRelayedLocalMoveGate(false, false, true, 4'999'550ULL, 1051ULL, 4'999'600LL, fence, tsGate, &timedOut),
            SoftKvm::RelayedLocalMoveGateDecision::DropPendingReturnWarpFence);
        EXPECT_TRUE(!timedOut);

        // injectThread 在 t = 5'000'000 us 完成 returnWarp：先写 tsGate，再 Ack 围栏
        tsGate.RecordWarpCompleted(seq, fence.PendingSeq(), 5'000'000LL);
        fence.Ack(seq);

        // 在途旧 MouseMoveRel(1080, 1896, ts=5'000'100)：即使时间戳晚于完成时刻，非远程态无条件丢弃！
        EXPECT_EQ(
            SoftKvm::EvaluateRelayedLocalMoveGate(false, true, true, 5'000'100ULL, 1052ULL, 5'000'200LL, fence, tsGate, &timedOut),
            SoftKvm::RelayedLocalMoveGateDecision::DropStaleRelInLocalState);
        EXPECT_TRUE(sm.BounceGuard().active);
        EXPECT_TRUE(!sm.BounceGuard().spatialCleared);

        // 返屏落位前在途旧 MouseMoveAbs(1080, 1896, ts=4'999'850 < 5'000'000)：精准拦截！
        EXPECT_EQ(
            SoftKvm::EvaluateRelayedLocalMoveGate(false, false, true, 4'999'850ULL, 1052ULL, 5'000'200LL, fence, tsGate, &timedOut),
            SoftKvm::RelayedLocalMoveGateDecision::DropPreReturnWarpTimestamp);
        EXPECT_TRUE(sm.BounceGuard().active);
        EXPECT_TRUE(!sm.BounceGuard().spatialCleared);

        // 首帧真实返屏后 MouseMoveAbs(5, 1896, ts=5'000'050 >= 5'000'000)：放行并立即 CAS 清零门控
        EXPECT_EQ(
            SoftKvm::EvaluateRelayedLocalMoveGate(false, false, true, 5'000'050ULL, 1052ULL, 5'000'250LL, fence, tsGate, &timedOut),
            SoftKvm::RelayedLocalMoveGateDecision::Allow);
        EXPECT_EQ(tsGate.CutoffMonoUs(), 0LL);

        // 喂入状态机：28ms BounceGuard 完整生效，向接缝微推不乒乓反弹回 Mac！
        auto afterFx = sm.OnLocalCursorAt(0.0, 1896.0, -5, 0, 1055LL, 1055ULL);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(!afterFx.sendCrossEnter.has_value());

        // 覆盖 50ms 超时自愈、时钟回退、非微秒时标降级、PooledRemoteFocus 透传与 Reset
        tsGate.RecordWarpCompleted(2ULL, 2ULL, 6'000'000LL);
        EXPECT_TRUE(!tsGate.ShouldDropStalePreWarpAbsMove(false, 5'999'000ULL, 6'001'000LL));
        EXPECT_EQ(tsGate.CutoffMonoUs(), 6'000'000LL);
        EXPECT_TRUE(!tsGate.ShouldDropStalePreWarpAbsMove(true, 5'999'000ULL, 6'050'000LL)); // >=50ms 自动清零
        EXPECT_EQ(tsGate.CutoffMonoUs(), 0LL);

        tsGate.RecordWarpCompleted(3ULL, 3ULL, 7'000'000LL);
        EXPECT_TRUE(!tsGate.ShouldDropStalePreWarpAbsMove(true, 6'999'000ULL, 6'999'500LL)); // 时钟回退防御清零
        EXPECT_EQ(tsGate.CutoffMonoUs(), 0LL);

        tsGate.RecordWarpCompleted(4ULL, 4ULL, 8'000'000LL);
        tsGate.Reset();
        EXPECT_EQ(tsGate.CutoffMonoUs(), 0LL);

        EXPECT_EQ(
            SoftKvm::EvaluateRelayedLocalMoveGate(true, true, true, 1'000ULL, 1060ULL, 9'000'000LL, fence, tsGate),
            SoftKvm::RelayedLocalMoveGateDecision::Allow);
    }

    // 95. M5-ServiceJump 根因 4：返屏自愈重试决策器与 OS 合法边界钳位豁免（含 L 形双屏死角）
    void TestM5ReturnWarpSelfHealingRetryAndOsClampBoundsExemption()
    {
        SoftKvm::ScreenClampBoundsI32 single1080{};
        single1080.hasVirtualScreen = true;
        single1080.virtLeft = 0;
        single1080.virtTop = 0;
        single1080.virtRight = 1920;
        single1080.virtBottom = 1080;
        single1080.pointInAnyMonitor = true;

        // 场景 A：旧 1x1 clip 未解导致钳回停泊点 (1080, 1896)，目标 (6, 1896) 偏差 1074 > 8 -> 最多重试 2 次并收敛
        SoftKvm::ScreenClampBoundsI32 portrait{};
        portrait.hasVirtualScreen = true;
        portrait.virtLeft = 0;
        portrait.virtTop = 0;
        portrait.virtRight = 2160;
        portrait.virtBottom = 3840;
        portrait.pointInAnyMonitor = true;

        auto const r0 = SoftKvm::EvaluateReturnWarpRetry(
            false, true, true, true, 6, 1896, 1080, 1896, 0u, 500ULL, portrait);
        EXPECT_TRUE(r0.shouldRetry);
        EXPECT_EQ(r0.reason, SoftKvm::ReturnWarpRetryStopReason::Retry);
        EXPECT_EQ(r0.targetErrorPx, 1074);

        auto const r1 = SoftKvm::EvaluateReturnWarpRetry(
            false, true, true, true, 6, 1896, 1080, 1896, 1u, 3'000ULL, portrait);
        EXPECT_TRUE(r1.shouldRetry);
        EXPECT_EQ(r1.reason, SoftKvm::ReturnWarpRetryStopReason::Retry);

        // 重试后落入 <= 8px 容差立即收敛
        auto const rConverged = SoftKvm::EvaluateReturnWarpRetry(
            false, true, true, true, 6, 1896, 12, 1899, 1u, 3'500ULL, portrait);
        EXPECT_TRUE(!rConverged.shouldRetry);
        EXPECT_EQ(rConverged.reason, SoftKvm::ReturnWarpRetryStopReason::LandedWithinTolerance);
        EXPECT_EQ(rConverged.targetErrorPx, 6);

        // 达到最大重试次数 (2) 停止
        auto const rMax = SoftKvm::EvaluateReturnWarpRetry(
            false, true, true, true, 6, 1896, 1080, 1896, 2u, 6'000ULL, portrait);
        EXPECT_TRUE(!rMax.shouldRetry);
        EXPECT_EQ(rMax.reason, SoftKvm::ReturnWarpRetryStopReason::MaxRetriesReached);

        // 超过总预算 12ms 硬上限停止
        auto const rBudget = SoftKvm::EvaluateReturnWarpRetry(
            false, true, true, true, 6, 1896, 1080, 1896, 0u, 11'000ULL, portrait);
        EXPECT_TRUE(!rBudget.shouldRetry);
        EXPECT_EQ(rBudget.reason, SoftKvm::ReturnWarpRetryStopReason::TotalBudgetExceeded);

        // 引擎停止或离开接收态立即中止
        auto const rStop = SoftKvm::EvaluateReturnWarpRetry(
            true, true, true, true, 6, 1896, 1080, 1896, 0u, 500ULL, portrait);
        EXPECT_TRUE(!rStop.shouldRetry);
        EXPECT_EQ(rStop.reason, SoftKvm::ReturnWarpRetryStopReason::EngineStoppingOrLeftState);

        auto const rLeft = SoftKvm::EvaluateReturnWarpRetry(
            false, false, true, true, 6, 1896, 1080, 1896, 0u, 500ULL, portrait);
        EXPECT_TRUE(!rLeft.shouldRetry);
        EXPECT_EQ(rLeft.reason, SoftKvm::ReturnWarpRetryStopReason::EngineStoppingOrLeftState);

        // 服务不可用或采样失败停止
        auto const rNoSample = SoftKvm::EvaluateReturnWarpRetry(
            false, true, true, false, 6, 1896, 1080, 1896, 0u, 500ULL, portrait);
        EXPECT_TRUE(!rNoSample.shouldRetry);
        EXPECT_EQ(rNoSample.reason, SoftKvm::ReturnWarpRetryStopReason::ServiceOrSampleUnavailable);

        // 场景 B：目标超出单屏右界 (1925, 540)，OS 合法钳位至 (1919, 540) -> 豁免不重试
        auto const clampedSingle = SoftKvm::ComputeExpectedOsClampedWarpTarget(1925, 540, single1080);
        EXPECT_EQ(clampedSingle.first, 1919);
        EXPECT_EQ(clampedSingle.second, 540);
        auto const rClampSingle = SoftKvm::EvaluateReturnWarpRetry(
            false, true, true, true, 1935, 540, 1919, 540, 0u, 500ULL, single1080);
        EXPECT_TRUE(!rClampSingle.shouldRetry);
        EXPECT_EQ(rClampSingle.reason, SoftKvm::ReturnWarpRetryStopReason::LandedAtOsClampBound);

        // 场景 C：L 形双屏死角坐标 (3000, 1300) 被 OS 钳位至最近显示器底边 (3000, 1079) -> 豁免不重试
        SoftKvm::ScreenClampBoundsI32 lShape{};
        lShape.hasVirtualScreen = true;
        lShape.virtLeft = 0;
        lShape.virtTop = 0;
        lShape.virtRight = 4480;
        lShape.virtBottom = 1440;
        lShape.pointInAnyMonitor = false;
        lShape.hasNearestMonitor = true;
        lShape.monLeft = 1920;
        lShape.monTop = 0;
        lShape.monRight = 4480;
        lShape.monBottom = 1080;

        auto const clampedL = SoftKvm::ComputeExpectedOsClampedWarpTarget(3000, 1300, lShape);
        EXPECT_EQ(clampedL.first, 3000);
        EXPECT_EQ(clampedL.second, 1079);
        auto const rClampL = SoftKvm::EvaluateReturnWarpRetry(
            false, true, true, true, 3000, 1300, 3000, 1078, 0u, 500ULL, lShape);
        EXPECT_TRUE(!rClampL.shouldRetry);
        EXPECT_EQ(rClampL.reason, SoftKvm::ReturnWarpRetryStopReason::LandedAtOsClampBound);
    }

    // 96. M5-ServiceJump 根因 4 & 5C：CrossOutFrameRecorder、诊断阈值解耦与 RemoteInjectQueue::parkWarpEpoch 语义
    void TestM5CrossOutFrameRecorderAndParkDiagThresholds()
    {
        // 1. 诊断阈值与拦截阈值严格解耦：150 < 320 < 800
        EXPECT_EQ(SoftKvm::ParkSnapFilter::kParkSpikeDiagThresholdPx, 150);
        EXPECT_EQ(SoftKvm::ParkSnapFilter::kDefaultRearmDist, 800);
        EXPECT_TRUE(SoftKvm::ParkSnapFilter::kParkSpikeDiagThresholdPx < 320);
        EXPECT_TRUE(320 < SoftKvm::ParkSnapFilter::kDefaultRearmDist);

        // 2. CrossOutFrameRecorder 精确记录前 8 帧，第 8 帧触发格式化，第 9+ 帧零开销跳过
        SoftKvm::CrossOutFrameRecorder rec;
        rec.Arm(42u, 1000ULL);
        EXPECT_TRUE(rec.active);
        EXPECT_TRUE(!rec.HasUnflushedSamples());

        for (size_t i = 0u; i < 7u; ++i)
        {
            bool const isRel = (i >= 2u);
            bool const awBefore = (i <= 2u);
            bool const awAfter = (i < 2u);
            bool const full = rec.RecordFrame(
                isRel,
                960 + static_cast<int32_t>(i * 5),
                520 - static_cast<int32_t>(i),
                960,
                520,
                static_cast<int32_t>(i * 5),
                -static_cast<int32_t>(i),
                awBefore,
                awAfter,
                1000ULL + i * 2ULL);
            EXPECT_TRUE(!full);
            EXPECT_TRUE(rec.active);
            EXPECT_TRUE(rec.HasUnflushedSamples());
        }
        bool const eighthFull = rec.RecordFrame(true, 999, 512, 960, 520, 39, -8, false, false, 1020ULL);
        EXPECT_TRUE(eighthFull);
        EXPECT_TRUE(!rec.active);
        EXPECT_EQ(rec.count, 8u);

        std::string const line = rec.FormatAndMarkFlushed("input_service");
        EXPECT_TRUE(line.find("[KVM-CROSS-OUT-FRAMES] sid=#42 src=input_service n=8") != std::string::npos);
        EXPECT_TRUE(line.find("#0 kind=abs pt=(960,520) anchor=(960,520) dx=0 dy=0 awaiting=1->1 dtMs=0") != std::string::npos);
        EXPECT_TRUE(line.find("#2 kind=rel") != std::string::npos);
        EXPECT_TRUE(line.find("awaiting=1->0") != std::string::npos);
        EXPECT_TRUE(line.find("#7 kind=rel pt=(999,512) anchor=(960,520) dx=39 dy=-8 awaiting=0->0 dtMs=20") != std::string::npos);
        EXPECT_TRUE(!rec.HasUnflushedSamples());

        // 第 9 帧短路跳过
        EXPECT_TRUE(!rec.RecordFrame(true, 1005, 510, 960, 520, 45, -10, false, false, 1025ULL));
        EXPECT_EQ(rec.count, 8u);

        // 短会话（不足 8 帧提前离开 PooledRemoteFocus）残余冲刷与复位
        rec.Arm(43u, 2000ULL);
        EXPECT_TRUE(!rec.RecordFrame(false, 10, 20, 960, 520, 0, 0, true, true, 2001ULL));
        EXPECT_TRUE(!rec.RecordFrame(true, 962, 521, 960, 520, 2, 1, true, false, 2005ULL));
        EXPECT_TRUE(rec.HasUnflushedSamples());
        std::string const shortLine = rec.FormatAndMarkFlushed("hook");
        EXPECT_TRUE(shortLine.find("[KVM-CROSS-OUT-FRAMES] sid=#43 src=hook n=2") != std::string::npos);
        EXPECT_TRUE(!rec.HasUnflushedSamples());
        rec.Reset();
        EXPECT_EQ(rec.count, 0u);

        // 3. RemoteInjectQueue::Enqueue 对 parkWarpEpoch 与 returnWarpSeq 的合并/清理语义（隐患 5C）
        SoftKvm::RemoteInjectQueue q;

        // 3a: 新 parkWarp(epoch=5) 覆盖旧 parkWarp(epoch=3) 取最大 epoch
        SoftKvm::PendingInjectOp oldPark{};
        oldPark.kind = SoftKvm::PendingInjectKind::WarpAbsolute;
        oldPark.sessionId = 0u;
        oldPark.x = 500;
        oldPark.y = 500;
        oldPark.parkWarpEpoch = 3ULL;
        q.Enqueue(oldPark);

        SoftKvm::PendingInjectOp newPark{};
        newPark.kind = SoftKvm::PendingInjectKind::WarpAbsolute;
        newPark.sessionId = 0u;
        newPark.x = 960;
        newPark.y = 520;
        newPark.parkWarpEpoch = 5ULL;
        q.Enqueue(newPark);

        auto ops1 = q.DrainAll();
        EXPECT_EQ(ops1.size(), 1u);
        EXPECT_EQ(ops1[0].parkWarpEpoch, 5ULL);
        EXPECT_EQ(ops1[0].returnWarpSeq, 0ULL);

        // 3b: 新 parkWarp(epoch=6) 覆盖未消费 sid==0 旧 returnWarp(seq=11)：同时保留 epoch=6 与 seq=11 供静默 Ack
        SoftKvm::PendingInjectOp oldRet{};
        oldRet.kind = SoftKvm::PendingInjectKind::WarpAbsolute;
        oldRet.sessionId = 0u;
        oldRet.x = 10;
        oldRet.y = 20;
        oldRet.returnWarpSeq = 11ULL;
        q.Enqueue(oldRet);

        SoftKvm::PendingInjectOp parkOverride{};
        parkOverride.kind = SoftKvm::PendingInjectKind::WarpAbsolute;
        parkOverride.sessionId = 0u;
        parkOverride.x = 960;
        parkOverride.y = 520;
        parkOverride.parkWarpEpoch = 6ULL;
        q.Enqueue(parkOverride);

        auto ops2 = q.DrainAll();
        EXPECT_EQ(ops2.size(), 1u);
        EXPECT_EQ(ops2[0].parkWarpEpoch, 6ULL);
        EXPECT_EQ(ops2[0].returnWarpSeq, 11ULL);

        // 3c: 新返屏 returnWarp(parkWarpEpoch=0, seq=12) 覆盖旧 parkWarp(epoch=6)：必须清除旧 parkWarpEpoch！
        q.Enqueue(parkOverride);
        SoftKvm::PendingInjectOp retOverride{};
        retOverride.kind = SoftKvm::PendingInjectKind::WarpAbsolute;
        retOverride.sessionId = 20u;
        retOverride.x = 6;
        retOverride.y = 1896;
        retOverride.returnWarpSeq = 12ULL;
        retOverride.parkWarpEpoch = 0ULL;
        q.Enqueue(retOverride);

        auto ops3 = q.DrainAll();
        EXPECT_EQ(ops3.size(), 1u);
        EXPECT_EQ(ops3[0].parkWarpEpoch, 0ULL);
        EXPECT_EQ(ops3[0].returnWarpSeq, 12ULL);
        EXPECT_EQ(ops3[0].sessionId, 20u);
    }

    // 96. W2: ParkSnapFilter 幽灵副屏接缝平行轴 OS 跳变免疫（竖直/水平、大跳/高位跳/近缝小跳、parkWarp 仍整帧清零）
    void TestParkSnapFilterGhostSeamParallelWarpImmunity()
    {
        SoftKvm::ParkSnapFilter filter;
        int32_t const anchorX = 1663;
        int32_t const anchorY = 783;

        // 1) x=2160 竖直内缝大跳：(2156, 1850) -> (2164, 1079) (-771px Y 跳变)
        filter.Arm(true, 2156, 1850, /*seamCtx=*/true, /*verticalSeam=*/true, /*internalLocalSeam=*/true, /*seamExitBoundary=*/2160);
        // MarkParked() 必须保留接缝上下文不变（防止异常退回 !cursorStationary 时丢失上下文）
        filter.MarkParked();
        EXPECT_TRUE(filter.hasSeamContext);
        EXPECT_TRUE(filter.isVerticalSeam);
        EXPECT_TRUE(filter.isInternalLocalSeam);
        EXPECT_EQ(filter.exitBoundary, 2160);

        // 重新装填含初值基线
        filter.Arm(true, 2156, 1850, true, true, true, 2160);
        auto const dBig = filter.ComputeDelta(2164, 1079, anchorX, anchorY, 256, 800, /*cursorStationary=*/false);
        EXPECT_EQ(dBig.first, 8);
        EXPECT_EQ(dBig.second, 0);
        EXPECT_EQ(filter.lastFilterReason, SoftKvm::ParkSnapFilterReason::AbsSeamParallelWarpSuppressed);
        EXPECT_EQ(std::string(SoftKvm::ParkSnapFilterReasonLabel(filter.lastFilterReason)), std::string("abs_seam_parallel_warp"));
        EXPECT_EQ(filter.lastHookX, 2164);
        EXPECT_EQ(filter.lastHookY, 1079);

        // 2) 近缝小跳：(2164, 1079) -> (2166, 1042) (-37px Y 跳变，|ptPerp - 2160| <= 96 且 absPar=37 >= 32 && 37 > 3*2+12)
        auto const dSmall = filter.ComputeDelta(2166, 1042, anchorX, anchorY, 256, 800, /*cursorStationary=*/false);
        EXPECT_EQ(dSmall.first, 2);
        EXPECT_EQ(dSmall.second, 0);
        EXPECT_EQ(filter.lastFilterReason, SoftKvm::ParkSnapFilterReason::AbsSeamParallelWarpSuppressed);

        // 3) 随后真实 parkWarp 落锚点 (1663, 783)：maxDist=0 <= 32，仍走 AbsWarpJumpSuppressed 返回 (0, 0)
        auto const dPark = filter.ComputeDelta(anchorX, anchorY, anchorX, anchorY, 256, 800, /*cursorStationary=*/false);
        EXPECT_EQ(dPark.first, 0);
        EXPECT_EQ(dPark.second, 0);
        EXPECT_EQ(filter.lastFilterReason, SoftKvm::ParkSnapFilterReason::AbsWarpJumpSuppressed);

        // 4) 实测 +222px 高位跳变：(2158, 716) -> (2163, 938)
        filter.Arm(true, 2158, 716, true, true, true, 2160);
        auto const dHigh = filter.ComputeDelta(2163, 938, anchorX, anchorY, 256, 800, /*cursorStationary=*/false);
        EXPECT_EQ(dHigh.first, 5);
        EXPECT_EQ(dHigh.second, 0);
        EXPECT_EQ(filter.lastFilterReason, SoftKvm::ParkSnapFilterReason::AbsSeamParallelWarpSuppressed);

        // 5) 水平边缝（isVerticalSeam=false）：清零 X、保留 Y
        filter.Arm(true, 900, 1076, true, /*verticalSeam=*/false, true, 1080);
        auto const dHoriz = filter.ComputeDelta(1150, 1084, 500, 500, 256, 800, /*cursorStationary=*/false);
        EXPECT_EQ(dHoriz.first, 0);
        EXPECT_EQ(dHoriz.second, 8);
        EXPECT_EQ(filter.lastFilterReason, SoftKvm::ParkSnapFilterReason::AbsSeamParallelWarpSuppressed);

        // Reset() 完整清零接缝上下文
        filter.Reset();
        EXPECT_TRUE(!filter.hasSeamContext);
        EXPECT_TRUE(filter.isVerticalSeam);
        EXPECT_TRUE(!filter.isInternalLocalSeam);
        EXPECT_EQ(filter.exitBoundary, 0);
    }

    // 97. W2: CheckSeamCrossing 与拖拽滞回 #23645 平行轴防污染
    void TestCheckSeamCrossingAndDragHysteresisParallelJumpAntiPollution()
    {
        auto makeInternalGeom = [](PeerLayout::AdjacencyEdge exitEdge) {
            SoftKvm::ResolvedCrossingGeometry g{};
            g.valid = true;
            g.localIsAnchor = true;
            g.localExitEdge = exitEdge;
            g.edgeOnAnchor = exitEdge;
            g.isInternalLocalSeam = true;
            g.localDisplay.displayKey = "win-main";
            g.localDisplay.isActive = true;
            g.localDisplay.boundsX = 0.0;
            g.localDisplay.boundsY = 0.0;
            g.localDisplay.boundsW = 2160.0;
            g.localDisplay.boundsH = 3840.0;
            g.localDisplay.orientedWidthMm = 340.0;
            g.localDisplay.orientedHeightMm = 600.0;
            g.peerDisplay.displayKey = "mac-1";
            g.peerDisplay.isActive = true;
            g.peerDisplay.boundsX = 0.0;
            g.peerDisplay.boundsY = 0.0;
            g.peerDisplay.boundsW = 2560.0;
            g.peerDisplay.boundsH = 1440.0;
            g.peerDisplay.orientedWidthMm = 597.0;
            g.peerDisplay.orientedHeightMm = 336.0;
            if (exitEdge == PeerLayout::AdjacencyEdge::Right || exitEdge == PeerLayout::AdjacencyEdge::Left)
            {
                g.seam.hasOverlap = true;
                g.seam.overlapMm = 336.0;
                g.seam.anchorStartMm = 0.0;
                g.seam.anchorEndMm = 336.0;
                g.seam.peerStartMm = 0.0;
                g.seam.peerEndMm = 336.0;
                g.seam.anchorStartLogical = 0.0;
                g.seam.anchorEndLogical = 3840.0;
                g.seam.peerStartLogical = 0.0;
                g.seam.peerEndLogical = 1440.0;
            }
            else
            {
                g.seam.hasOverlap = true;
                g.seam.overlapMm = 340.0;
                g.seam.anchorStartMm = 0.0;
                g.seam.anchorEndMm = 340.0;
                g.seam.peerStartMm = 0.0;
                g.seam.peerEndMm = 340.0;
                g.seam.anchorStartLogical = 0.0;
                g.seam.anchorEndLogical = 2160.0;
                g.seam.peerStartLogical = 0.0;
                g.seam.peerEndLogical = 2560.0;
            }
            return g;
        };

        // 1) Right 内缝：正常 45° 斜向跨出仍线性插值；异常平行跳变保持 py 不污染
        {
            auto const rightGeom = makeInternalGeom(PeerLayout::AdjacencyEdge::Right);
            auto diagHit = SoftKvm::CheckSeamCrossing(rightGeom, std::make_pair(2154.0, 1000.0), 2164.0, 1010.0, 10, 10, false, false);
            EXPECT_TRUE(diagHit.has_value());
            EXPECT_NEAR(diagHit->crossY, 1006.0, 0.01);

            auto bigJump = SoftKvm::CheckSeamCrossing(rightGeom, std::make_pair(2156.0, 1850.0), 2164.0, 1079.0, 8, -771, false, false);
            EXPECT_TRUE(bigJump.has_value());
            EXPECT_NEAR(bigJump->crossY, 1850.0, 0.01);

            // 规则 2：parSpan=36 >= 32 && 36 > 4*4+12=28
            auto smallJump = SoftKvm::CheckSeamCrossing(rightGeom, std::make_pair(2158.0, 1000.0), 2162.0, 1036.0, 4, 36, false, false);
            EXPECT_TRUE(smallJump.has_value());
            EXPECT_NEAR(smallJump->crossY, 1000.0, 0.01);
        }

        // 2) Left / Bottom / Top 内缝异常平行跳变均保持入缝前坐标不被插值污染
        {
            auto const leftGeom = makeInternalGeom(PeerLayout::AdjacencyEdge::Left);
            auto leftJump = SoftKvm::CheckSeamCrossing(leftGeom, std::make_pair(4.0, 1200.0), -4.0, 1300.0, -8, 100, false, false);
            EXPECT_TRUE(leftJump.has_value());
            EXPECT_NEAR(leftJump->crossY, 1200.0, 0.01);

            auto const bottomGeom = makeInternalGeom(PeerLayout::AdjacencyEdge::Bottom);
            auto bottomDiag = SoftKvm::CheckSeamCrossing(bottomGeom, std::make_pair(800.0, 3834.0), 810.0, 3844.0, 10, 10, false, false);
            EXPECT_TRUE(bottomDiag.has_value());
            EXPECT_NEAR(bottomDiag->crossX, 806.0, 0.01);
            auto bottomJump = SoftKvm::CheckSeamCrossing(bottomGeom, std::make_pair(800.0, 3834.0), 920.0, 3842.0, 120, 8, false, false);
            EXPECT_TRUE(bottomJump.has_value());
            EXPECT_NEAR(bottomJump->crossX, 800.0, 0.01);

            auto const topGeom = makeInternalGeom(PeerLayout::AdjacencyEdge::Top);
            auto topJump = SoftKvm::CheckSeamCrossing(topGeom, std::make_pair(800.0, 4.0), 750.0, -4.0, -50, -8, false, false);
            EXPECT_TRUE(topJump.has_value());
            EXPECT_NEAR(topJump->crossX, 800.0, 0.01);
        }

        // 3) 多帧拖拽滞回 #23645 经过 EvaluateCrossingWithDragHysteresis 复调 CheckSeamCrossing 仍保持入缝前 py
        PeerProtocol::PeerDisplayDescriptor wMain{};
        wMain.displayKey = "win-main"; wMain.isActive = true; wMain.isPrimary = true;
        wMain.boundsX = 0.0; wMain.boundsY = 0.0; wMain.boundsW = 2160.0; wMain.boundsH = 3840.0;
        wMain.orientedWidthMm = 340.0; wMain.orientedHeightMm = 600.0;
        PeerProtocol::PeerDisplayDescriptor wGhost{};
        wGhost.displayKey = "win-ghost"; wGhost.isActive = true;
        wGhost.boundsX = 2160.0; wGhost.boundsY = 0.0; wGhost.boundsW = 1920.0; wGhost.boundsH = 1080.0;
        wGhost.orientedWidthMm = 597.0; wGhost.orientedHeightMm = 336.0;
        PeerProtocol::PeerDisplayDescriptor macMid{};
        macMid.displayKey = "mac-mid"; macMid.isActive = true; macMid.isPrimary = true;
        macMid.boundsX = 0.0; macMid.boundsY = 0.0; macMid.boundsW = 2560.0; macMid.boundsH = 1440.0;
        macMid.orientedWidthMm = 597.0; macMid.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host"; winTopo.hostName = "Win"; winTopo.os = "windows";
        winTopo.activeDisplayCount = 2; winTopo.displays = { wMain, wGhost };
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host"; macTopo.hostName = "Mac"; macTopo.os = "macos";
        macTopo.activeDisplayCount = 1; macTopo.displays = { macMid };
        PeerProtocol::UnifiedWorkspaceLayout unified{};
        unified.v = 2; unified.updatedAtMs = 1000; unified.updatedByHostId = "win-host";
        unified.displays = {
            { "win-host", "windows", "Win", "win-main",  "", 0, "Win Main",  false, true,  0, 340.0, 600.0, 2160.0, 3840.0,   0.0, 0.0, "" },
            { "mac-host", "macos",   "Mac", "mac-mid",   "", 0, "Mac Mid",   false, true,  0, 597.0, 336.0, 2560.0, 1440.0, 340.0, 0.0, "" },
            { "win-host", "windows", "Win", "win-ghost", "", 0, "Win Ghost", false, false, 0, 597.0, 336.0, 1920.0, 1080.0, 937.0, 0.0, "" },
        };

        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{}; cfg.enabled = true; cfg.role = SoftKvm::KvmRole::Controller;
        sm.Configure(cfg, "win-host");
        sm.UpdateUnifiedContext(true, winTopo, macTopo, unified);
        EXPECT_TRUE(sm.Geometries()[0].isInternalLocalSeam);
        sm.ToggleCrossingMode(2000);

        // 基准入缝点 (2158, 1000)
        auto const expectedEntry = SoftKvm::MapLocalCrossingToPeerEntry(sm.Geometries()[0], 2159.0, 1000.0);
        auto const pollutedEntry = SoftKvm::MapLocalCrossingToPeerEntry(sm.Geometries()[0], 2159.0, 1016.0);
        (void)sm.OnLocalCursorAt(2158.0, 1000.0, 2, 0, 2010, 2010, true);
        // 帧 2：越界仅 2px (<6px) 并带 36px 平行跳变 -> 挂起滞回且锁定入缝前锚点 (2158, 1000)
        auto holdFx = sm.OnLocalCursorAt(2162.0, 1036.0, 4, 36, 2020, 2020, true);
        EXPECT_TRUE(!holdFx.sendCrossEnter.has_value());
        // 帧 3：越界 8px (>=6px) 并继续带 80px 平行跳变 -> 放行跨出且 entryY 保持未污染值（来自 crossY=1000.0）
        auto crossFx = sm.OnLocalCursorAt(2168.0, 1080.0, 6, 44, 2040, 2040, true);
        EXPECT_TRUE(crossFx.sendCrossEnter.has_value());
        EXPECT_NEAR(crossFx.sendCrossEnter->entryY, expectedEntry.second, 0.01);
        EXPECT_TRUE(std::fabs(crossFx.sendCrossEnter->entryY - pollutedEntry.second) > 5.0);
        EXPECT_TRUE(crossFx.parkExitEdge.has_value());
        EXPECT_EQ(*crossFx.parkExitEdge, PeerLayout::AdjacencyEdge::Right);
        EXPECT_TRUE(crossFx.parkIsInternalLocalSeam);
    }

    // 98. W2: EntryBounceGuard 幽灵副屏逃逸回收（继续外推补判跨出；向主屏回拉绝不误触发且归位/清零）
    void TestEntryBounceGuardInternalGhostDisplayEscapeRecovery()
    {
        PeerProtocol::PeerDisplayDescriptor wMain{};
        wMain.displayKey = "win-main"; wMain.isActive = true; wMain.isPrimary = true;
        wMain.boundsX = 0.0; wMain.boundsY = 0.0; wMain.boundsW = 2160.0; wMain.boundsH = 3840.0;
        wMain.orientedWidthMm = 340.0; wMain.orientedHeightMm = 600.0;
        PeerProtocol::PeerDisplayDescriptor wGhost{};
        wGhost.displayKey = "win-ghost"; wGhost.isActive = true;
        wGhost.boundsX = 2160.0; wGhost.boundsY = 0.0; wGhost.boundsW = 1920.0; wGhost.boundsH = 1080.0;
        wGhost.orientedWidthMm = 597.0; wGhost.orientedHeightMm = 336.0;
        PeerProtocol::PeerDisplayDescriptor macMid{};
        macMid.displayKey = "mac-mid"; macMid.isActive = true; macMid.isPrimary = true;
        macMid.boundsX = 0.0; macMid.boundsY = 0.0; macMid.boundsW = 2560.0; macMid.boundsH = 1440.0;
        macMid.orientedWidthMm = 597.0; macMid.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host"; winTopo.hostName = "Win"; winTopo.os = "windows";
        winTopo.activeDisplayCount = 2; winTopo.displays = { wMain, wGhost };
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host"; macTopo.hostName = "Mac"; macTopo.os = "macos";
        macTopo.activeDisplayCount = 1; macTopo.displays = { macMid };
        PeerProtocol::UnifiedWorkspaceLayout unified{};
        unified.v = 2; unified.updatedAtMs = 1000; unified.updatedByHostId = "win-host";
        unified.displays = {
            { "win-host", "windows", "Win", "win-main",  "", 0, "Win Main",  false, true,  0, 340.0, 600.0, 2160.0, 3840.0,    0.0, 0.0, "" },
            { "mac-host", "macos",   "Mac", "mac-mid",   "", 0, "Mac Mid",   false, true,  0, 597.0, 336.0, 2560.0, 1440.0,  340.0, 0.0, "" },
            // 幽灵副屏在 OS 虚拟坐标中紧贴 win-main 右边 (x=2160)，但在逻辑工作区中未与 mac-mid 接缝，仅构造单一 win-main->mac-mid 内接缝
            { "win-host", "windows", "Win", "win-ghost", "", 0, "Win Ghost", false, false, 0, 597.0, 336.0, 1920.0, 1080.0, 2000.0, 0.0, "" },
        };

        auto setupReturnedSm = [&](SoftKvm::SoftKvmStateMachine& sm, uint64_t returnMs) {
            SoftKvm::SoftKvmConfig cfg{}; cfg.enabled = true; cfg.role = SoftKvm::KvmRole::Controller;
            sm.Configure(cfg, "win-host");
            sm.UpdateUnifiedContext(true, winTopo, macTopo, unified);
            EXPECT_EQ(sm.Geometries().size(), 1u);
            EXPECT_TRUE(sm.Geometries()[0].isInternalLocalSeam);
            sm.ToggleCrossingMode(returnMs - 200);
            (void)sm.OnLocalCursorAt(2154.0, 900.0, 10, 0, static_cast<int64_t>(returnMs - 100), returnMs - 100);
            auto crossOut = sm.OnLocalCursorAt(2164.0, 900.0, 10, 0, static_cast<int64_t>(returnMs - 50), returnMs - 50);
            EXPECT_TRUE(crossOut.sendCrossEnter.has_value());
            SoftKvm::KvmCrossLeaveMessage leave{};
            leave.sessionId = crossOut.sendCrossEnter->sessionId;
            leave.returnDisplayKey = "win-main";
            leave.returnX = 2154.0;
            leave.returnY = 900.0;
            auto retFx = sm.OnRemoteCrossLeave(leave, returnMs);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_TRUE(sm.BounceGuard().active);
            EXPECT_TRUE(retFx.warpLocalCursor.has_value());
            EXPECT_NEAR(retFx.warpLocalCursor->first, 2153.0, 1.5);
        };

        // 场景 A：+15ms 滑入幽灵副屏 x=2168，+32ms 继续外推至 x=2180 -> 补判跨出成功！
        {
            uint64_t const t0 = 5000ULL;
            SoftKvm::SoftKvmStateMachine sm;
            setupReturnedSm(sm, t0);
            auto escaped = sm.OnLocalCursorAt(2168.0, 900.0, 14, 0, static_cast<int64_t>(t0 + 15), t0 + 15);
            EXPECT_TRUE(!escaped.sendCrossEnter.has_value());
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);

            auto recovered = sm.OnLocalCursorAt(2180.0, 900.0, 12, 0, static_cast<int64_t>(t0 + 32), t0 + 32);
            EXPECT_TRUE(recovered.sendCrossEnter.has_value());
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_EQ(recovered.sendCrossEnter->targetDisplayKey, std::string("mac-mid"));
            EXPECT_TRUE(recovered.parkExitEdge.has_value());
            EXPECT_EQ(*recovered.parkExitEdge, PeerLayout::AdjacencyEdge::Right);
            EXPECT_TRUE(recovered.parkIsInternalLocalSeam);
        }

        // 场景 B 对照：+15ms 滑入幽灵副屏 x=2168，+32ms 向主屏回拉至 x=2162 -> 2150 -> 绝不误触发跨出！
        {
            uint64_t const t0 = 6000ULL;
            SoftKvm::SoftKvmStateMachine sm;
            setupReturnedSm(sm, t0);
            auto escaped = sm.OnLocalCursorAt(2168.0, 900.0, 14, 0, static_cast<int64_t>(t0 + 15), t0 + 15);
            EXPECT_TRUE(!escaped.sendCrossEnter.has_value());

            auto pull1 = sm.OnLocalCursorAt(2162.0, 900.0, -6, 0, static_cast<int64_t>(t0 + 32), t0 + 32);
            EXPECT_TRUE(!pull1.sendCrossEnter.has_value());
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);

            auto pull2 = sm.OnLocalCursorAt(2150.0, 900.0, -12, 0, static_cast<int64_t>(t0 + 40), t0 + 40);
            EXPECT_TRUE(!pull2.sendCrossEnter.has_value());
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);

            // 回到主屏 >= 14px 内区（2159 - 2140 = 19 >= 14）后 spatialCleared 清零锁存点
            auto cleared = sm.OnLocalCursorAt(2140.0, 900.0, -10, 0, static_cast<int64_t>(t0 + 50), t0 + 50);
            EXPECT_TRUE(!cleared.sendCrossEnter.has_value());
            EXPECT_TRUE(sm.BounceGuard().spatialCleared);
        }
    }

    // 99. W2: 对称 v2 Path A 返回激活跨屏拖拽 & ShouldRouteIncomingDragToReverseInbound 500ms 宽限期
    void TestSymmetricV2CrossEnterPathAReturnsActiveCrossedDrag()
    {
        SoftKvm::CrossedDragSessionState s{};
        s.active = true;
        s.dragId = "drag-sym-v2-path-a";
        s.token = "tok-sym-v2-path-a";
        s.kvmSessionId = 42u;
        s.gestureId = 9u;
        s.captureHwndValue = 0xCAFEu;
        s.parkedX = 1663;
        s.parkedY = 783;
        s.iconKind = ClipboardSync::DragFileIconKind::Generic;
        s.itemCount = 1u;

        SoftKvm::DeferredSourceDragCoordinator coord;
        coord.BeginCrossedDrag(s);
        EXPECT_TRUE(coord.IsCrossedDragActive());

        auto const d = coord.OnReturnedToSourceViaCrossLeave();
        EXPECT_EQ(d.kind, SoftKvm::DeferredDragTransitionKind::PathAReturnSource);
        EXPECT_TRUE(d.sendDragCancel);
        EXPECT_TRUE(d.revokeDragToken);
        EXPECT_TRUE(!d.runSafeSourceCancel);
        EXPECT_TRUE(d.preserveLocalLeftDrag);
        EXPECT_TRUE(!coord.IsCrossedDragActive());

        // 500ms 宽限期内命中，超期失效，physicalLeftDownInRemote=false 恒不命中
        EXPECT_TRUE(SoftKvm::ShouldRouteIncomingDragToReverseInbound(
            SoftKvm::KvmState::PooledLocalFocus, true, 1000, 1000));
        EXPECT_TRUE(SoftKvm::ShouldRouteIncomingDragToReverseInbound(
            SoftKvm::KvmState::PooledLocalFocus, true, 1500, 1000));
        EXPECT_TRUE(!SoftKvm::ShouldRouteIncomingDragToReverseInbound(
            SoftKvm::KvmState::PooledLocalFocus, true, 1501, 1000));
        EXPECT_TRUE(!SoftKvm::ShouldRouteIncomingDragToReverseInbound(
            SoftKvm::KvmState::PooledLocalFocus, false, 1200, 1000));
    }

    // 回归 1：Locked + 对端 0 活跃屏（含断连）收到 OnRemoteCrossEnter（v1 & v2 leaseOwnerHostId）严格拒收不抖动
    void TestOnRemoteCrossEnterLockedZeroPeerDisplayRejects()
    {
        ZeroDisplayScenarioFixture fix{};
        for (auto& d : fix.macTopo.displays) d.isActive = false;
        fix.macTopo.activeDisplayCount = 0;

        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        sm.Configure(cfg, "win-host");
        sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
        EXPECT_EQ(sm.CurrentPoolMode(), SoftKvm::PoolMode::Locked);

        // v1 CrossEnter（无 leaseOwnerHostId）
        SoftKvm::KvmCrossEnterMessage enterV1{};
        enterV1.sessionId = 301;
        enterV1.fromHostId = "mac-host";
        enterV1.targetDisplayKey = fix.winPortrait.displayKey;
        enterV1.entryX = 2100.0;
        enterV1.entryY = 1920.0;
        enterV1.swapCmdCtrl = true;
        enterV1.tsMs = 1000;

        auto fxV1 = sm.OnRemoteCrossEnter(enterV1, 1000);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
        EXPECT_EQ(sm.CurrentPoolMode(), SoftKvm::PoolMode::Locked);
        EXPECT_TRUE(!sm.IsCrossingToggleActive());
        EXPECT_TRUE(!fxV1.warpLocalCursor.has_value());
        EXPECT_TRUE(!fxV1.setLocalCursorLocked.has_value());
        EXPECT_TRUE(!fxV1.hideAndParkLocalCursor.has_value());
        EXPECT_TRUE(!fxV1.runLocalKeyUpSweep);
        EXPECT_TRUE(!fxV1.inheritedLeaseOwnerHostId.has_value());
        EXPECT_TRUE(fxV1.sendControlSync.has_value());
        EXPECT_EQ(fxV1.sendControlSync->sessionId, 301u);
        EXPECT_EQ(fxV1.sendControlSync->action, std::string("emergency_reclaim"));
        EXPECT_EQ(fxV1.sendControlSync->reason, std::string("no_active_peer_display"));

        // v2 CrossEnter（携带 leaseOwnerHostId 与 unifiedTsUs）
        SoftKvm::KvmCrossEnterMessage enterV2 = enterV1;
        enterV2.sessionId = 302;
        enterV2.leaseOwnerHostId = "mac-host";
        enterV2.unifiedTsUs = 1234567;
        enterV2.heldButtonsMask = 1u;

        auto fxV2 = sm.OnRemoteCrossEnter(enterV2, 1050);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
        EXPECT_EQ(sm.CurrentPoolMode(), SoftKvm::PoolMode::Locked);
        EXPECT_TRUE(!sm.IsCrossingToggleActive());
        EXPECT_TRUE(!fxV2.warpLocalCursor.has_value());
        EXPECT_TRUE(!fxV2.inheritedLeaseOwnerHostId.has_value());
        EXPECT_TRUE(fxV2.sendControlSync.has_value());
        EXPECT_EQ(fxV2.sendControlSync->sessionId, 302u);
        EXPECT_EQ(fxV2.sendControlSync->action, std::string("emergency_reclaim"));
        EXPECT_EQ(fxV2.sendControlSync->reason, std::string("no_active_peer_display"));

        // 对端断连时拒收原因应为 peer_disconnected
        ZeroDisplayScenarioFixture discFix{};
        sm.UpdateUnifiedContext(false, discFix.winTopo, discFix.macTopo, discFix.unified);
        auto fxDisc = sm.OnRemoteCrossEnter(enterV2, 1100);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
        EXPECT_EQ(sm.CurrentPoolMode(), SoftKvm::PoolMode::Locked);
        EXPECT_TRUE(!fxDisc.warpLocalCursor.has_value());
        EXPECT_TRUE(fxDisc.sendControlSync.has_value());
        EXPECT_EQ(fxDisc.sendControlSync->action, std::string("emergency_reclaim"));
        EXPECT_EQ(fxDisc.sendControlSync->reason, std::string("peer_disconnected"));
    }

    // 回归 2：PooledRemoteFocus + 对端 0 活跃屏收到 OnRemoteCrossEnter -> 释放捕获、warp 落点并直接收敛 Locked + crossing_mode_sync(false)
    void TestOnRemoteCrossEnterPooledRemoteFocusZeroPeerDisplayConverges()
    {
        ZeroDisplayScenarioFixture fix{};
        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        sm.Configure(cfg, "win-host");
        sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);

        sm.ToggleCrossingMode(1000);
        sm.OnLocalCursorAt(2159.0, 1920.0, 20, 0, 1050, 1050, false);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        uint32_t const outboundSid = sm.ActiveSessionId();

        // 对端失去全部活跃屏后仍发来 0x30 归还焦点
        for (auto& d : fix.macTopo.displays) d.isActive = false;
        fix.macTopo.activeDisplayCount = 0;
        sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);

        SoftKvm::KvmCrossEnterMessage enter{};
        enter.sessionId = outboundSid + 1u;
        enter.prevSessionId = outboundSid;
        enter.fromHostId = "mac-host";
        enter.targetDisplayKey = fix.winPortrait.displayKey;
        enter.entryX = 2100.0;
        enter.entryY = 1920.0;
        enter.swapCmdCtrl = true;
        enter.tsMs = 1200;

        auto fx = sm.OnRemoteCrossEnter(enter, 1200);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
        EXPECT_EQ(sm.CurrentPoolMode(), SoftKvm::PoolMode::Locked);
        EXPECT_EQ(sm.ActiveSessionId(), 0u);
        EXPECT_TRUE(!sm.IsCrossingToggleActive());
        EXPECT_TRUE(fx.setLocalCursorLocked.has_value() && !(*fx.setLocalCursorLocked));
        EXPECT_TRUE(fx.hideAndParkLocalCursor.has_value() && !(*fx.hideAndParkLocalCursor));
        EXPECT_TRUE(fx.warpLocalCursor.has_value());
        EXPECT_NEAR(fx.warpLocalCursor->first, 2100.0, 0.01);
        EXPECT_NEAR(fx.warpLocalCursor->second, 1920.0, 0.01);
        EXPECT_TRUE(fx.runLocalKeyUpSweep);
        EXPECT_TRUE(fx.crossingActiveChanged.has_value() && !(*fx.crossingActiveChanged));
        EXPECT_TRUE(!fx.updatePortalVisual.has_value()
            || fx.updatePortalVisual->mode == SoftKvm::PortalVisualMode::Hidden);
        EXPECT_EQ(sm.LastVisual().mode, SoftKvm::PortalVisualMode::Hidden);
        EXPECT_TRUE(fx.sendControlSync.has_value());
        EXPECT_EQ(fx.sendControlSync->sessionId, 0u);
        EXPECT_EQ(fx.sendControlSync->action, std::string("crossing_mode_sync"));
        EXPECT_TRUE(fx.sendControlSync->crossingActive.has_value() && !(*fx.sendControlSync->crossingActive));
        EXPECT_EQ(fx.sendControlSync->reason, std::string("no_active_peer_display"));
    }

    // 回归 3：Locked + 本机已初始化但 0 活跃屏收到 OnRemoteCrossEnter -> 保持 Locked 并回发 local_no_active_display
    void TestOnRemoteCrossEnterLockedZeroLocalDisplayRejects()
    {
        ZeroDisplayScenarioFixture fix{};
        fix.winTopo.displays[0].isActive = false;
        fix.winTopo.activeDisplayCount = 0;

        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        sm.Configure(cfg, "win-host");
        sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);

        SoftKvm::KvmCrossEnterMessage enter{};
        enter.sessionId = 401;
        enter.fromHostId = "mac-host";
        enter.targetDisplayKey = fix.winPortrait.displayKey;
        enter.entryX = 2100.0;
        enter.entryY = 1920.0;
        enter.swapCmdCtrl = true;
        enter.tsMs = 1000;

        auto fx = sm.OnRemoteCrossEnter(enter, 1000);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
        EXPECT_EQ(sm.CurrentPoolMode(), SoftKvm::PoolMode::Locked);
        EXPECT_TRUE(!fx.warpLocalCursor.has_value());
        EXPECT_TRUE(!fx.runLocalKeyUpSweep);
        EXPECT_TRUE(fx.sendControlSync.has_value());
        EXPECT_EQ(fx.sendControlSync->sessionId, 401u);
        EXPECT_EQ(fx.sendControlSync->action, std::string("emergency_reclaim"));
        EXPECT_EQ(fx.sendControlSync->reason, std::string("local_no_active_display"));
    }

    // 回归 4：ReconcileActiveTopology 在 PooledLocalFocus + PooledCursorLocked 下豁免对端失屏，但本机 0 活跃屏仍须强退
    void TestReconcilePooledCursorLockedTopologyGates()
    {
        // Case A: PooledCursorLocked 下对端失屏 -> 保持 PooledLocalFocus + PooledCursorLocked
        {
            ZeroDisplayScenarioFixture fix{};
            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{};
            cfg.enabled = true;
            sm.Configure(cfg, "win-host");
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);

            sm.ToggleCrossingMode(1000);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_EQ(sm.CurrentPoolMode(), SoftKvm::PoolMode::PooledOpen);
            sm.SetCursorLocked(true, 1050);
            EXPECT_EQ(sm.CurrentPoolMode(), SoftKvm::PoolMode::PooledCursorLocked);

            // 对端失去全部活跃屏 -> 豁免，绝不误拆
            for (auto& d : fix.macTopo.displays) d.isActive = false;
            fix.macTopo.activeDisplayCount = 0;
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);

            auto peerLostFx = sm.ReconcileActiveTopology(1100);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_EQ(sm.CurrentPoolMode(), SoftKvm::PoolMode::PooledCursorLocked);
            EXPECT_TRUE(!peerLostFx.runLocalKeyUpSweep);
            EXPECT_TRUE(!peerLostFx.sendControlSync.has_value());

            // 本机也失去全部活跃屏 -> 不可豁免，必须强退 Locked + runLocalKeyUpSweep + emergency_reclaim
            fix.winTopo.displays[0].isActive = false;
            fix.winTopo.activeDisplayCount = 0;
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);

            auto localLostFx = sm.ReconcileActiveTopology(1200);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
            EXPECT_EQ(sm.CurrentPoolMode(), SoftKvm::PoolMode::Locked);
            EXPECT_TRUE(localLostFx.runLocalKeyUpSweep);
            EXPECT_TRUE(localLostFx.sendControlSync.has_value());
            EXPECT_EQ(localLostFx.sendControlSync->action, std::string("emergency_reclaim"));
            EXPECT_EQ(localLostFx.sendControlSync->reason, std::string("local_no_active_display"));
        }

        // Case B: PooledOpen 下区分 peer_disconnected / no_active_peer_display / no_overlapping_seam
        {
            ZeroDisplayScenarioFixture fix{};
            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{};
            cfg.enabled = true;
            sm.Configure(cfg, "win-host");
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);
            sm.ToggleCrossingMode(1000);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_EQ(sm.CurrentPoolMode(), SoftKvm::PoolMode::PooledOpen);

            sm.UpdateUnifiedContext(false, fix.winTopo, fix.macTopo, fix.unified);
            auto discFx = sm.ReconcileActiveTopology(1050);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
            EXPECT_TRUE(discFx.sendControlSync.has_value());
            EXPECT_EQ(discFx.sendControlSync->action, std::string("crossing_mode_sync"));
            EXPECT_EQ(discFx.sendControlSync->reason, std::string("peer_disconnected"));

            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);
            sm.ToggleCrossingMode(1100);
            for (auto& d : fix.macTopo.displays) d.isActive = false;
            fix.macTopo.activeDisplayCount = 0;
            sm.UpdateUnifiedContext(true, fix.winTopo, fix.macTopo, fix.unified);
            auto noPeerFx = sm.ReconcileActiveTopology(1150);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
            EXPECT_TRUE(noPeerFx.sendControlSync.has_value());
            EXPECT_EQ(noPeerFx.sendControlSync->reason, std::string("no_active_peer_display"));

            ZeroDisplayScenarioFixture seamFix{};
            PeerProtocol::UnifiedWorkspaceLayout emptyLayout{};
            sm.UpdateUnifiedContext(true, seamFix.winTopo, seamFix.macTopo, seamFix.unified);
            sm.ToggleCrossingMode(1200);
            sm.UpdateUnifiedContext(true, seamFix.winTopo, seamFix.macTopo, emptyLayout);
            auto noSeamFx = sm.ReconcileActiveTopology(1250);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
            EXPECT_TRUE(noSeamFx.sendControlSync.has_value());
            EXPECT_EQ(noSeamFx.sendControlSync->reason, std::string("no_overlapping_seam"));
        }
    }

    // 103. anti-hijack: 并发 auto_pool + auto_pool_keep_focus 3ms 竞态、senderIdleMs 活跃度零乒乓、3xEsc 暂停铁闸与时钟对齐
    void TestAntiHijackConcurrentAutoPoolActivityZeroPingPongAndClockAlignment()
    {
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-1"; macDisp.isActive = true;
        macDisp.boundsX = 0; macDisp.boundsY = 0; macDisp.boundsW = 2560; macDisp.boundsH = 1440;
        macDisp.orientedWidthMm = 597.0; macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-1"; winDisp.isActive = true;
        winDisp.boundsX = 0; winDisp.boundsY = 0; winDisp.boundsW = 1920; winDisp.boundsH = 1080;
        winDisp.orientedWidthMm = 597.0; winDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-uuid"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1; macTopo.displays = { macDisp };
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-uuid"; winTopo.os = "windows"; winTopo.activeDisplayCount = 1; winTopo.displays = { winDisp };
        auto layout = PeerLayout::MakeDefaultLayout("mac-uuid", macDisp, "win-uuid", winDisp, 1000);

        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;

        // 1) senderIdleMs JSON 序列化/反序列化与旧版省略字段兼容
        {
            auto msgWithIdle = SoftKvm::MakeCrossingModeSyncMessage(
                7u, true, false, 1770000000100LL, "auto_pool",
                PeerProtocol::kKvmSymmetricProtocolVersion,
                "win-uuid", "win-uuid", "win-uuid",
                std::nullopt, std::nullopt, 200LL);
            std::string json = SoftKvm::SerializeKvmControlSync(msgWithIdle);
            EXPECT_TRUE(json.find("\"senderIdleMs\":200") != std::string::npos);
            auto parsed = SoftKvm::ParseKvmControlSync(json);
            EXPECT_TRUE(parsed.has_value());
            EXPECT_TRUE(parsed->senderIdleMs.has_value() && *parsed->senderIdleMs == 200LL);
            EXPECT_TRUE(*parsed == msgWithIdle);

            auto legacy = SoftKvm::ParseKvmControlSync(
                "{\"sessionId\":7,\"action\":\"crossing_mode_sync\",\"crossingActive\":true,\"reason\":\"auto_pool\",\"epochMs\":1770000000100}");
            EXPECT_TRUE(legacy.has_value());
            EXPECT_TRUE(!legacy->senderIdleMs.has_value());
        }

        // 2) CanonicalClock::ClockBiasMs 大小写不敏感 ASCII 对称比较
        {
            PeerLayout::CanonicalClock clkLower;
            PeerLayout::CanonicalClock clkUpper;
            clkLower.RecordSample(1000, 1500, 1010); // peer - local ~= +495ms
            clkUpper.RecordSample(1000, 1500, 1010);
            // "AA-HOST" < "bb-host" (ASCII 小写比较下 AA-HOST 仍为锚点 0，不因大写与小写混排反转)
            EXPECT_EQ(clkLower.ClockBiasMs("AA-HOST", "bb-host", true), 0LL);
            EXPECT_EQ(clkUpper.ClockBiasMs("BB-HOST", "aa-host", true), clkUpper.PeerMinusLocalOffsetMs());
            EXPECT_EQ(clkUpper.ClockBiasMs("aa-host", "BB-HOST", true), 0LL);
        }

        // 3) 3ms 并发竞态：Win 刚入 PooledLocalFocus（idle=200ms, mono=50000, wall=1770000000000），
        //    收到 Mac 的 auto_pool(epoch 更大, senderIdleMs=3000) -> Win 保住 PooledLocalFocus 并回发 auto_pool_keep_focus(senderIdleMs=200)，
        //    Mac 收到后收敛至 PooledRemoteFocus，发出 notifyCrossing 且 0 乒乓！
        {
            SoftKvm::SoftKvmStateMachine winSm;
            SoftKvm::SoftKvmStateMachine macSm;
            winSm.Configure(cfg, "win-uuid", "windows");
            macSm.Configure(cfg, "mac-uuid", "macos");
            winSm.UpdateContext(true, winTopo, macTopo, layout);
            macSm.UpdateContext(true, macTopo, winTopo, layout);

            winSm.RecordLocalPhysicalInput(49800); // idle = 200ms at mono=50000
            macSm.RecordLocalPhysicalInput(47000); // idle = 3000ms at mono=50000

            auto winAuto = winSm.ReconcileAutoPool(50000LL, 1770000000000LL);
            auto macAuto = macSm.ReconcileAutoPool(50000LL, 1770000000003LL); // Mac 时钟快 3ms
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_TRUE(winAuto.sendControlSync.has_value());
            EXPECT_TRUE(macAuto.sendControlSync.has_value());
            EXPECT_EQ(winAuto.sendControlSync->epochMs, 1770000000000LL);
            EXPECT_EQ(macAuto.sendControlSync->epochMs, 1770000000003LL);
            EXPECT_TRUE(winAuto.sendControlSync->senderIdleMs.has_value() && *winAuto.sendControlSync->senderIdleMs == 200LL);
            EXPECT_TRUE(macAuto.sendControlSync->senderIdleMs.has_value() && *macAuto.sendControlSync->senderIdleMs == 3000LL);

            auto winRecvMac = winSm.OnRemoteControlSync(*macAuto.sendControlSync, 50003ULL, false, false, 1770000000003LL);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_EQ(winSm.ActiveFocusHostId(), std::string("win-uuid"));
            EXPECT_TRUE(!winRecvMac.hideAndParkLocalCursor.value_or(false));
            EXPECT_TRUE(winRecvMac.sendControlSync.has_value());
            EXPECT_EQ(winRecvMac.sendControlSync->reason, std::string("auto_pool_keep_focus"));
            EXPECT_TRUE(winRecvMac.sendControlSync->senderIdleMs.has_value() && *winRecvMac.sendControlSync->senderIdleMs == 203LL);
            EXPECT_TRUE(winRecvMac.sendControlSync->epochMs >= 1770000000004LL);

            auto macRecvKeep = macSm.OnRemoteControlSync(*winRecvMac.sendControlSync, 50006ULL, false, false, 1770000000006LL);
            EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_EQ(macSm.ActiveFocusHostId(), std::string("win-uuid"));
            EXPECT_TRUE(macRecvKeep.hideAndParkLocalCursor.value_or(false));
            EXPECT_TRUE(macRecvKeep.notifyCrossing.has_value());
            EXPECT_EQ(macRecvKeep.notifyCrossing->kind, SoftKvm::CrossingNotificationKind::Activated);
            EXPECT_TRUE(!macRecvKeep.sendControlSync.has_value()); // 0 乒乓
        }

        // 4) 本地闲置 3000ms、对端活跃 50ms -> 本地从 PooledLocalFocus 平滑收敛至 PooledRemoteFocus，
        //    必须发射 notifyCrossing（修复 PooledLocalFocus -> PooledRemoteFocus 漏发 HUD 通知 Bug）且 0 乒乓
        {
            SoftKvm::SoftKvmStateMachine winSm;
            winSm.Configure(cfg, "win-uuid", "windows");
            winSm.UpdateContext(true, winTopo, macTopo, layout);
            winSm.RecordLocalPhysicalInput(60000);
            (void)winSm.ReconcileAutoPool(63000LL, 1770000010000LL); // idle = 3000ms
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);

            auto peerActiveAuto = SoftKvm::MakeCrossingModeSyncMessage(
                12u, true, false, 1770000010005LL, "auto_pool",
                PeerProtocol::kKvmSymmetricProtocolVersion,
                "mac-uuid", "mac-uuid", "mac-uuid",
                std::nullopt, std::nullopt, 50LL);
            auto fx = winSm.OnRemoteControlSync(peerActiveAuto, 63005ULL, false, false, 1770000010005LL);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_EQ(winSm.ActiveFocusHostId(), std::string("mac-uuid"));
            EXPECT_TRUE(fx.hideAndParkLocalCursor.value_or(false));
            EXPECT_TRUE(!fx.sendControlSync.has_value()); // 0 乒乓
            EXPECT_TRUE(fx.notifyCrossing.has_value());
            EXPECT_EQ(fx.notifyCrossing->kind, SoftKvm::CrossingNotificationKind::Activated);
            EXPECT_EQ(fx.notifyCrossing->reason, std::string("auto_pool"));
        }

        // 5) senderIdleMs 相等平局 -> UnifiedEventPrecedence 确定性裁决且 0 乒乓（验证双方向 epoch 均收敛到 Mac）
        for (int dir = 0; dir < 2; ++dir)
        {
            SoftKvm::SoftKvmStateMachine winSm;
            SoftKvm::SoftKvmStateMachine macSm;
            winSm.Configure(cfg, "win-uuid", "windows");
            macSm.Configure(cfg, "mac-uuid", "macos");
            winSm.UpdateContext(true, winTopo, macTopo, layout);
            macSm.UpdateContext(true, macTopo, winTopo, layout);

            winSm.RecordLocalPhysicalInput(70000);
            macSm.RecordLocalPhysicalInput(70000);
            int64_t const winEpoch = (dir == 0) ? 1770000020005LL : 1770000020000LL;
            int64_t const macEpoch = (dir == 0) ? 1770000020000LL : 1770000020005LL;
            auto winAuto = winSm.ReconcileAutoPool(70200LL, winEpoch);
            auto macAuto = macSm.ReconcileAutoPool(70200LL, macEpoch);

            auto winFx = winSm.OnRemoteControlSync(*macAuto.sendControlSync, 70200ULL, false, false, 1770000020006LL);
            auto macFx = macSm.OnRemoteControlSync(*winAuto.sendControlSync, 70200ULL, false, false, 1770000020006LL);
            if (macFx.sendControlSync.has_value())
            {
                auto winConverge = winSm.OnRemoteControlSync(*macFx.sendControlSync, 70200ULL, false, false, 1770000020007LL);
                EXPECT_TRUE(!winConverge.sendControlSync.has_value());
            }
            if (winFx.sendControlSync.has_value())
            {
                auto macConverge = macSm.OnRemoteControlSync(*winFx.sendControlSync, 70200ULL, false, false, 1770000020007LL);
                EXPECT_TRUE(!macConverge.sendControlSync.has_value());
            }
            EXPECT_EQ(macSm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_EQ(winSm.ActiveFocusHostId(), std::string("mac-uuid"));
            EXPECT_EQ(macSm.ActiveFocusHostId(), std::string("mac-uuid"));
        }

        // 6) 3xEsc 暂停后收到 auto_pool / auto_pool_keep_focus -> 拒收 emergency_reclaim_paused 且不污染水位、不清除暂停标志
        {
            SoftKvm::SoftKvmStateMachine winSm;
            winSm.Configure(cfg, "win-uuid", "windows");
            winSm.UpdateContext(true, winTopo, macTopo, layout);
            (void)winSm.ReconcileAutoPool(80000LL, 1770000030000LL);
            (void)winSm.OnEmergencyReclaim(1770000031000LL);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
            EXPECT_TRUE(winSm.EmergencyReclaimPausedAutoPool());
            int64_t const pausedEpoch = winSm.Ledger().poolEpochMs;

            auto peerAuto = SoftKvm::MakeCrossingModeSyncMessage(
                20u, true, false, pausedEpoch + 500, "auto_pool",
                PeerProtocol::kKvmSymmetricProtocolVersion,
                "mac-uuid", "mac-uuid", "mac-uuid", std::nullopt, std::nullopt, 10LL);
            auto rej1 = winSm.OnRemoteControlSync(peerAuto, 81500ULL, false, false, 1770000031500LL);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
            EXPECT_TRUE(winSm.EmergencyReclaimPausedAutoPool());
            EXPECT_EQ(winSm.Ledger().poolEpochMs, pausedEpoch);
            EXPECT_TRUE(rej1.sendControlSync.has_value());
            EXPECT_EQ(rej1.sendControlSync->action, std::string(SoftKvm::kControlActionCrossingModeReject));
            EXPECT_EQ(rej1.sendControlSync->reason, std::string("emergency_reclaim_paused"));

            auto peerKeep = SoftKvm::MakeCrossingModeSyncMessage(
                21u, true, false, pausedEpoch + 600, "auto_pool_keep_focus",
                PeerProtocol::kKvmSymmetricProtocolVersion,
                "mac-uuid", "mac-uuid", "mac-uuid", std::nullopt, std::nullopt, 5LL);
            auto rej2 = winSm.OnRemoteControlSync(peerKeep, 81600ULL, false, false, 1770000031600LL);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
            EXPECT_TRUE(winSm.EmergencyReclaimPausedAutoPool());
            EXPECT_EQ(winSm.Ledger().poolEpochMs, pausedEpoch);
            EXPECT_TRUE(rej2.sendControlSync.has_value());
            EXPECT_EQ(rej2.sendControlSync->reason, std::string("emergency_reclaim_paused"));
        }

        // 7) TickWatchdog 单调 nowMs 与墙钟 epochNowMs 严格分离验证
        {
            SoftKvm::SoftKvmStateMachine winSm;
            winSm.Configure(cfg, "win-uuid", "windows");
            winSm.UpdateContext(true, winTopo, macTopo, layout);
            (void)winSm.ReconcileAutoPool(1000LL, 1770000040000LL);
            SoftKvm::KvmCrossEnterMessage enter{};
            enter.sessionId = 55u; enter.fromHostId = "mac-uuid"; enter.targetDisplayKey = "win-1";
            enter.entryX = 100.0; enter.entryY = 500.0; enter.tsMs = 1770000040100LL;
            (void)winSm.OnRemoteCrossEnter(enter, 1100ULL);
            auto wdFx = winSm.TickWatchdog(2601ULL, 1770000042601LL);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
            EXPECT_TRUE(wdFx.sendControlSync.has_value());
            EXPECT_EQ(wdFx.sendControlSync->epochMs, 1770000042601LL);
            EXPECT_EQ(winSm.RecentLocalFocusGuardUntilMs(), 2601LL + SoftKvm::kAutoPoolLocalFocusGuardMs);
        }
    }

    // 104. anti-hijack: abort_safety 校准异常退出冷却后不自动重入也不被劫持进 PooledRemoteFocus
    void TestAntiHijackCalibrationAbortExitNoReentryOrHijack()
    {
        auto const abortPlan = SoftKvm::ResolveCalibrationExitPoolPlan(/*preserveRequested=*/false, /*isKvmEnabled=*/true);
        EXPECT_TRUE(!abortPlan.shouldReconcileAutoPoolImmediately);
        EXPECT_EQ(abortPlan.autoPoolBackoffMs, SoftKvm::kCalibrationAbortExitAutoPoolBackoffMs);
        EXPECT_EQ(abortPlan.incomingSyncCooldownMs, SoftKvm::kCalibrationAbortExitAutoPoolBackoffMs);
        EXPECT_TRUE(!abortPlan.shouldAutoReevaluateAfterBackoff);

        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-1"; macDisp.isActive = true;
        macDisp.boundsX = 0; macDisp.boundsY = 0; macDisp.boundsW = 2560; macDisp.boundsH = 1440;
        macDisp.orientedWidthMm = 597.0; macDisp.orientedHeightMm = 336.0;
        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-1"; winDisp.isActive = true;
        winDisp.boundsX = 0; winDisp.boundsY = 0; winDisp.boundsW = 1920; winDisp.boundsH = 1080;
        winDisp.orientedWidthMm = 597.0; winDisp.orientedHeightMm = 336.0;
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-uuid"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1; macTopo.displays = { macDisp };
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-uuid"; winTopo.os = "windows"; winTopo.activeDisplayCount = 1; winTopo.displays = { winDisp };
        auto layout = PeerLayout::MakeDefaultLayout("mac-uuid", macDisp, "win-uuid", winDisp, 1000);

        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        SoftKvm::SoftKvmStateMachine winSm;
        winSm.Configure(cfg, "win-uuid", "windows");
        winSm.UpdateContext(true, winTopo, macTopo, layout);

        // 模拟校准异常退出：nowMs = 10000，武装 ArmRecentLocalFocusGuard(nowMs + 2000 + 5000 = 17000)
        int64_t const exitMonoMs = 10000LL;
        winSm.ArmRecentLocalFocusGuard(exitMonoMs + static_cast<int64_t>(abortPlan.autoPoolBackoffMs) + SoftKvm::kAutoPoolLocalFocusGuardMs);
        EXPECT_EQ(winSm.RecentLocalFocusGuardUntilMs(), 17000LL);
        EXPECT_TRUE(winSm.CurrentLocalInputIdleMs(12500LL).has_value() && *winSm.CurrentLocalInputIdleMs(12500LL) == 0LL);

        // 冷却结束（now=12500ms）后收到对端 auto_pool -> 绝不被劫持进 PooledRemoteFocus，保持 PooledLocalFocus
        auto peerAuto = SoftKvm::MakeCrossingModeSyncMessage(
            30u, true, false, 1770000050000LL, "auto_pool",
            PeerProtocol::kKvmSymmetricProtocolVersion,
            "mac-uuid", "mac-uuid", "mac-uuid", std::nullopt, std::nullopt, 500LL);
        auto fx = winSm.OnRemoteControlSync(peerAuto, 12500ULL, false, false, 1770000050000LL);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_EQ(winSm.ActiveFocusHostId(), std::string("win-uuid"));
        EXPECT_TRUE(!fx.hideAndParkLocalCursor.value_or(false));
        EXPECT_TRUE(fx.sendControlSync.has_value());
        EXPECT_EQ(fx.sendControlSync->reason, std::string("auto_pool_keep_focus"));
    }

    // 105. anti-hijack: ShouldSuppressCrossingHud 策略（PooledRemoteFocus 严禁静默吞 HUD）
    void TestAntiHijackShouldSuppressCrossingHudPolicy()
    {
        // PooledRemoteFocus 下任何原因一律绝不静默
        EXPECT_TRUE(!SoftKvm::ShouldSuppressCrossingHud(
            SoftKvm::CrossingNotificationKind::Activated, "auto_pool", SoftKvm::KvmState::PooledRemoteFocus));
        EXPECT_TRUE(!SoftKvm::ShouldSuppressCrossingHud(
            SoftKvm::CrossingNotificationKind::Activated, " AUTO_POOL ", SoftKvm::KvmState::PooledRemoteFocus));
        EXPECT_TRUE(!SoftKvm::ShouldSuppressCrossingHud(
            SoftKvm::CrossingNotificationKind::Activated, "auto_pool_keep_focus", SoftKvm::KvmState::PooledRemoteFocus));
        EXPECT_TRUE(!SoftKvm::ShouldSuppressCrossingHud(
            SoftKvm::CrossingNotificationKind::CursorLocked, "cursor_lock_on", SoftKvm::KvmState::PooledRemoteFocus));
        EXPECT_TRUE(!SoftKvm::ShouldSuppressCrossingHud(
            SoftKvm::CrossingNotificationKind::DeactivatedCursorLockedOnPeer, "auto_pool", SoftKvm::KvmState::PooledRemoteFocus));
        EXPECT_TRUE(!SoftKvm::ShouldSuppressCrossingHud(
            SoftKvm::CrossingNotificationKind::CursorUnlocked, "cursor_lock_off", SoftKvm::KvmState::PooledRemoteFocus));

        // PooledLocalFocus 下仅对后台 auto_pool / auto_pool_keep_focus 保持免打扰
        EXPECT_TRUE(SoftKvm::ShouldSuppressCrossingHud(
            SoftKvm::CrossingNotificationKind::Activated, "auto_pool", SoftKvm::KvmState::PooledLocalFocus));
        EXPECT_TRUE(SoftKvm::ShouldSuppressCrossingHud(
            SoftKvm::CrossingNotificationKind::Activated, " AUTO_POOL ", SoftKvm::KvmState::PooledLocalFocus));
        EXPECT_TRUE(SoftKvm::ShouldSuppressCrossingHud(
            SoftKvm::CrossingNotificationKind::Activated, "auto_pool_keep_focus", SoftKvm::KvmState::PooledLocalFocus));
        EXPECT_TRUE(!SoftKvm::ShouldSuppressCrossingHud(
            SoftKvm::CrossingNotificationKind::Activated, "toggle_on", SoftKvm::KvmState::PooledLocalFocus));
        EXPECT_TRUE(!SoftKvm::ShouldSuppressCrossingHud(
            SoftKvm::CrossingNotificationKind::CursorLocked, "cursor_lock_on", SoftKvm::KvmState::PooledLocalFocus));
    }

    // 106. anti-hijack: 0x34 进入 PooledRemoteFocus 前的拓扑与接缝门禁（含合法无头模式豁免）
    void TestAntiHijackTopologyAndSeamGatesBeforeRemoteFocus()
    {
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-1"; macDisp.isActive = true;
        macDisp.boundsX = 0; macDisp.boundsY = 0; macDisp.boundsW = 2560; macDisp.boundsH = 1440;
        macDisp.orientedWidthMm = 597.0; macDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-1"; winDisp.isActive = true;
        winDisp.boundsX = 0; winDisp.boundsY = 0; winDisp.boundsW = 1920; winDisp.boundsH = 1080;
        winDisp.orientedWidthMm = 597.0; winDisp.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-uuid"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1; macTopo.displays = { macDisp };
        PeerProtocol::PeerHostTopology darkMacTopo = macTopo;
        darkMacTopo.activeDisplayCount = 0;
        darkMacTopo.displays[0].isActive = false;

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-uuid"; winTopo.os = "windows"; winTopo.activeDisplayCount = 1; winTopo.displays = { winDisp };
        PeerProtocol::PeerHostTopology headlessWinTopo{};
        headlessWinTopo.hostId = "win-uuid"; headlessWinTopo.os = "windows"; headlessWinTopo.activeDisplayCount = 0;

        auto validLayout = PeerLayout::MakeDefaultLayout("mac-uuid", macDisp, "win-uuid", winDisp, 1000);
        auto noSeamLayout = validLayout;
        noSeamLayout.adjacency.offsetMm = 3000.0; // 无重叠接缝

        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        auto peerSync = SoftKvm::MakeCrossingModeSyncMessage(
            40u, true, false, 1770000060000LL, "toggle_on",
            PeerProtocol::kKvmSymmetricProtocolVersion,
            "mac-uuid", "mac-uuid", "mac-uuid");

        // 1) 未连接 -> 拒收 peer_disconnected，保持 Locked 且不污染水位
        {
            SoftKvm::SoftKvmStateMachine winSm;
            winSm.Configure(cfg, "win-uuid", "windows");
            winSm.UpdateContext(false, winTopo, macTopo, validLayout);
            auto fx = winSm.OnRemoteControlSync(peerSync, 1000ULL, false, false, 1770000060000LL);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
            EXPECT_EQ(winSm.Ledger().poolEpochMs, 0LL);
            EXPECT_TRUE(!fx.hideAndParkLocalCursor.value_or(false));
            EXPECT_TRUE(fx.sendControlSync.has_value());
            EXPECT_EQ(fx.sendControlSync->reason, std::string("peer_disconnected"));
        }

        // 2) 对端 0 活跃屏 -> 拒收 no_active_peer_display，保持 Locked、不隐藏光标、不污染水位
        {
            SoftKvm::SoftKvmStateMachine winSm;
            winSm.Configure(cfg, "win-uuid", "windows");
            winSm.UpdateContext(true, winTopo, darkMacTopo, validLayout);
            auto fx = winSm.OnRemoteControlSync(peerSync, 1000ULL, false, false, 1770000060000LL);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
            EXPECT_EQ(winSm.Ledger().poolEpochMs, 0LL);
            EXPECT_TRUE(!fx.hideAndParkLocalCursor.value_or(false));
            EXPECT_TRUE(fx.sendControlSync.has_value());
            EXPECT_EQ(fx.sendControlSync->action, std::string(SoftKvm::kControlActionCrossingModeReject));
            EXPECT_EQ(fx.sendControlSync->reason, std::string("no_active_peer_display"));
        }

        // 3) 本机有活跃屏但无有效重叠接缝 -> 拒收 no_overlapping_seam，保持 Locked
        {
            SoftKvm::SoftKvmStateMachine winSm;
            winSm.Configure(cfg, "win-uuid", "windows");
            winSm.UpdateContext(true, winTopo, macTopo, noSeamLayout);
            auto fx = winSm.OnRemoteControlSync(peerSync, 1000ULL, false, false, 1770000060000LL);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
            EXPECT_EQ(winSm.Ledger().poolEpochMs, 0LL);
            EXPECT_TRUE(!fx.hideAndParkLocalCursor.value_or(false));
            EXPECT_TRUE(fx.sendControlSync.has_value());
            EXPECT_EQ(fx.sendControlSync->action, std::string(SoftKvm::kControlActionCrossingModeReject));
            EXPECT_EQ(fx.sendControlSync->reason, std::string("no_overlapping_seam"));

            // 已在 PooledRemoteFocus 后接缝消失 -> ReconcileActiveTopology 安全退回 Locked
            winSm.UpdateContext(true, winTopo, macTopo, validLayout);
            (void)winSm.OnRemoteControlSync(peerSync, 1050ULL, false, false, 1770000060050LL);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            winSm.UpdateContext(true, winTopo, macTopo, noSeamLayout);
            auto recFx = winSm.ReconcileActiveTopology(1100ULL, 1770000060100LL);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
            EXPECT_TRUE(recFx.setLocalCursorLocked.has_value() && !(*recFx.setLocalCursorLocked));
            EXPECT_TRUE(recFx.hideAndParkLocalCursor.has_value() && !(*recFx.hideAndParkLocalCursor));
        }

        // 4) 本机 0 活跃屏（合法无头模式）+ 对端有活跃屏 -> 豁免接缝门禁并正常进入 PooledRemoteFocus
        {
            SoftKvm::SoftKvmStateMachine winSm;
            winSm.Configure(cfg, "win-uuid", "windows");
            winSm.UpdateContext(true, headlessWinTopo, macTopo, noSeamLayout);
            auto fx = winSm.OnRemoteControlSync(peerSync, 1000ULL, false, false, 1770000060000LL);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_EQ(winSm.ActiveFocusHostId(), std::string("mac-uuid"));
            EXPECT_TRUE(fx.hideAndParkLocalCursor.value_or(false));
            EXPECT_TRUE(!fx.sendControlSync.has_value());
        }
    }

    // 107. anti-hijack: PooledRemoteFocus + PooledCursorLocked 下 3xEsc 100% 脱困
    void TestAntiHijackPooledRemoteFocusCursorLockedTripleEscEscape()
    {
        PeerProtocol::PeerDisplayDescriptor macDisp{};
        macDisp.displayKey = "mac-1"; macDisp.isActive = true;
        macDisp.boundsX = 0; macDisp.boundsY = 0; macDisp.boundsW = 2560; macDisp.boundsH = 1440;
        macDisp.orientedWidthMm = 597.0; macDisp.orientedHeightMm = 336.0;
        PeerProtocol::PeerDisplayDescriptor winDisp{};
        winDisp.displayKey = "win-1"; winDisp.isActive = true;
        winDisp.boundsX = 0; winDisp.boundsY = 0; winDisp.boundsW = 1920; winDisp.boundsH = 1080;
        winDisp.orientedWidthMm = 597.0; winDisp.orientedHeightMm = 336.0;
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-uuid"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1; macTopo.displays = { macDisp };
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-uuid"; winTopo.os = "windows"; winTopo.activeDisplayCount = 1; winTopo.displays = { winDisp };
        auto layout = PeerLayout::MakeDefaultLayout("mac-uuid", macDisp, "win-uuid", winDisp, 1000);

        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        SoftKvm::SoftKvmStateMachine winSm;
        winSm.Configure(cfg, "win-uuid", "windows");
        winSm.UpdateContext(true, winTopo, macTopo, layout);

        auto peerSync = SoftKvm::MakeCrossingModeSyncMessage(
            60u, true, false, 1770000070000LL, "toggle_on",
            PeerProtocol::kKvmSymmetricProtocolVersion,
            "mac-uuid", "mac-uuid", "mac-uuid");
        (void)winSm.OnRemoteControlSync(peerSync, 2000ULL, false, false, 1770000070000LL);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_EQ(winSm.CurrentPoolMode(), SoftKvm::PoolMode::PooledOpen);

        auto lockFx = winSm.ToggleCursorLock(1770000070100LL);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_EQ(winSm.CurrentPoolMode(), SoftKvm::PoolMode::PooledCursorLocked);
        EXPECT_TRUE(lockFx.notifyCrossing.has_value());
        EXPECT_EQ(lockFx.notifyCrossing->kind, SoftKvm::CrossingNotificationKind::CursorLocked);

        // 3 次非 repeat Esc 触发紧急收回（含中间 repeat 过滤验证）
        SoftKvm::EmergencyEscDetector esc;
        EXPECT_TRUE(!esc.RecordEscPress(2100ULL, false));
        EXPECT_TRUE(!esc.RecordEscPress(2150ULL, true));  // repeat 不计入
        EXPECT_TRUE(!esc.RecordEscPress(2200ULL, false));
        EXPECT_TRUE(esc.RecordEscPress(2350ULL, false));

        auto reclaimFx = winSm.OnEmergencyReclaim(1770000070350LL);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_EQ(winSm.CurrentPoolMode(), SoftKvm::PoolMode::Locked);
        EXPECT_TRUE(reclaimFx.setLocalCursorLocked.has_value() && !(*reclaimFx.setLocalCursorLocked));
        EXPECT_TRUE(reclaimFx.hideAndParkLocalCursor.has_value() && !(*reclaimFx.hideAndParkLocalCursor));
        EXPECT_TRUE(winSm.EmergencyReclaimPausedAutoPool());
    }

    // 108. 校准期贴边防误跨阻尼墙（蓝轨/滑块悬停 0 误跨 + 1.0x/1.5x/2.0x 推力阈值 + 4 DIP 退回清零 + 250ms 滑窗过期）
    void TestCalibrationEdgeDampingWallBlueZoneAndDpiThresholds()
    {
        auto makeScaledPair = [](double winW, double winH, uint32_t winPxW, uint32_t winPxH, double winScale,
                                 double macW, double macH, uint32_t macPxW, uint32_t macPxH, double macScale) {
            struct PairFix
            {
                PeerProtocol::PeerDisplayDescriptor winDisp{};
                PeerProtocol::PeerDisplayDescriptor macDisp{};
                PeerProtocol::PeerHostTopology winTopo{};
                PeerProtocol::PeerHostTopology macTopo{};
                PeerProtocol::SharedPeerLayout layout{};
                SoftKvm::SoftKvmStateMachine winSm;
            };
            PairFix fix{};
            fix.winDisp.displayKey = "win-4k";
            fix.winDisp.isActive = true;
            fix.winDisp.isPrimary = true;
            fix.winDisp.boundsX = 0.0; fix.winDisp.boundsY = 0.0;
            fix.winDisp.boundsW = winW; fix.winDisp.boundsH = winH;
            fix.winDisp.pixelWidth = winPxW; fix.winDisp.pixelHeight = winPxH;
            fix.winDisp.scaleFactor = winScale;
            fix.winDisp.orientedWidthMm = 597.0; fix.winDisp.orientedHeightMm = 336.0;

            fix.macDisp.displayKey = "mac-retina";
            fix.macDisp.isActive = true;
            fix.macDisp.isPrimary = true;
            fix.macDisp.boundsX = 0.0; fix.macDisp.boundsY = 0.0;
            fix.macDisp.boundsW = macW; fix.macDisp.boundsH = macH;
            fix.macDisp.pixelWidth = macPxW; fix.macDisp.pixelHeight = macPxH;
            fix.macDisp.scaleFactor = macScale;
            fix.macDisp.orientedWidthMm = 345.0; fix.macDisp.orientedHeightMm = 223.0;

            fix.winTopo.hostId = "win-host";
            fix.winTopo.os = "windows";
            fix.winTopo.activeDisplayCount = 1;
            fix.winTopo.displays = { fix.winDisp };

            fix.macTopo.hostId = "mac-host";
            fix.macTopo.os = "macos";
            fix.macTopo.activeDisplayCount = 1;
            fix.macTopo.displays = { fix.macDisp };

            fix.layout = PeerLayout::MakeDefaultLayout("win-host", fix.winDisp, "mac-host", fix.macDisp, 1000);
            SoftKvm::SoftKvmConfig cfg{};
            cfg.enabled = true;
            cfg.role = SoftKvm::KvmRole::Controller;
            fix.winSm.Configure(cfg, "win-host", "windows");
            fix.winSm.UpdateContext(true, fix.winTopo, fix.macTopo, fix.layout);
            (void)fix.winSm.SetCalibrationFreeCross(true, 1000);
            return fix;
        };

        // (1) 4K 1.5x (3840x2160, scale=1.5 -> threshold=54px, retreatReset=6px)：蓝轨 [2..48px] 与滑块 [2..96px] 悬停 100% 不误跨
        {
            auto fix = makeScaledPair(3840.0, 2160.0, 3840u, 2160u, 1.5, 1512.0, 982.0, 3024u, 1964u, 2.0);
            EXPECT_NEAR(SoftKvm::EffectiveCalibrationDpiScale(fix.winDisp), 1.5, 1e-6);
            EXPECT_EQ(fix.winSm.State(), SoftKvm::KvmState::PooledLocalFocus);

            uint64_t t = 1100ULL;
            double const hoverOffsets[] = { 96.0, 64.0, 48.0, 32.0, 16.0, 6.0, 3.0, 2.0 };
            for (double dist : hoverOffsets)
            {
                double const x = 3839.0 - dist;
                auto fx = fix.winSm.OnLocalCursorAt(x, 1080.0, 20, 0, static_cast<int64_t>(t), t);
                EXPECT_TRUE(!fx.sendCrossEnter.has_value());
                EXPECT_EQ(fix.winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
                t += 10ULL;
            }

            // 顶死物理右缘 (3839.0, dPerp=0)：推 40px (< 54px) 仍拦截
            auto p1 = fix.winSm.OnLocalCursorAt(3839.0, 1080.0, 20, 0, 2000, 2000);
            EXPECT_TRUE(!p1.sendCrossEnter.has_value());
            auto p2 = fix.winSm.OnLocalCursorAt(3839.0, 1080.0, 20, 0, 2040, 2040);
            EXPECT_TRUE(!p2.sendCrossEnter.has_value());
            EXPECT_EQ(fix.winSm.State(), SoftKvm::KvmState::PooledLocalFocus);

            // 再推 14px (累计 54px >= 54px，250ms 内) -> 顺利跨出，且落点为 macOS Retina 40pt！
            auto p3 = fix.winSm.OnLocalCursorAt(3839.0, 1080.0, 14, 0, 2080, 2080);
            EXPECT_TRUE(p3.sendCrossEnter.has_value());
            EXPECT_EQ(fix.winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_NEAR(p3.sendCrossEnter->entryX, 40.0, 0.01);
        }

        // (2) 4K 2.0x (3840x2160, scale=2.0 -> threshold=72px, retreatReset=8px)：蓝轨/滑块 [2..64px] 0 误跨；60px < 72px 不跨；72px 顺利跨
        {
            auto fix = makeScaledPair(3840.0, 2160.0, 3840u, 2160u, 2.0, 1512.0, 982.0, 3024u, 1964u, 2.0);
            EXPECT_NEAR(SoftKvm::EffectiveCalibrationDpiScale(fix.winDisp), 2.0, 1e-6);

            uint64_t t = 1100ULL;
            for (double dist : { 64.0, 48.0, 32.0, 12.0, 4.0, 2.0 })
            {
                auto fx = fix.winSm.OnLocalCursorAt(3839.0 - dist, 1080.0, 30, 0, static_cast<int64_t>(t), t);
                EXPECT_TRUE(!fx.sendCrossEnter.has_value());
                t += 10ULL;
            }

            // 推 30 + 30 = 60px < 72px -> 拦截
            EXPECT_TRUE(!fix.winSm.OnLocalCursorAt(3839.0, 1080.0, 30, 0, 2000, 2000).sendCrossEnter.has_value());
            EXPECT_TRUE(!fix.winSm.OnLocalCursorAt(3839.0, 1080.0, 30, 0, 2050, 2050).sendCrossEnter.has_value());

            // 向内退回 9px (> 4.0 * 2.0 = 8.0px) -> 累积清零
            EXPECT_TRUE(!fix.winSm.OnLocalCursorAt(3830.0, 1080.0, -9, 0, 2070, 2070).sendCrossEnter.has_value());
            EXPECT_TRUE(!fix.winSm.CalibrationEdgeDamping().active);

            // 回到边上再推 30px（若未清零会 60+30=90>=72 误跨；已清零则 30<72 拦截）
            EXPECT_TRUE(!fix.winSm.OnLocalCursorAt(3839.0, 1080.0, 30, 0, 2090, 2090).sendCrossEnter.has_value());
            // 再补推 42px -> 30+42=72 >= 72 -> 顺利跨出
            auto crossed = fix.winSm.OnLocalCursorAt(3839.0, 1080.0, 42, 0, 2120, 2120);
            EXPECT_TRUE(crossed.sendCrossEnter.has_value());
            EXPECT_EQ(fix.winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        }

        // (3) 1.0x 屏 (1920x1080, scale=1.0 -> threshold=36px, retreatReset=4px)：<36 不跨、>250ms 滑窗过期清零、>=36 顺利跨
        {
            auto fix = makeScaledPair(1920.0, 1080.0, 1920u, 1080u, 1.0, 2560.0, 1440.0, 2560u, 1440u, 1.0);
            // t=1000 推 20px (<36)
            EXPECT_TRUE(!fix.winSm.OnLocalCursorAt(1919.0, 540.0, 20, 0, 1000, 1000).sendCrossEnter.has_value());
            // t=1150 推 15px (合计 35 < 36)
            EXPECT_TRUE(!fix.winSm.OnLocalCursorAt(1919.0, 540.0, 15, 0, 1150, 1150).sendCrossEnter.has_value());
            // t=1260 (1260 - 1000 = 260 > 250ms，t=1000 的 20px 过期，仅剩 t=1150 的 15px) 再推 15px -> 合计 30 < 36 -> 仍拦截
            EXPECT_TRUE(!fix.winSm.OnLocalCursorAt(1919.0, 540.0, 15, 0, 1260, 1260).sendCrossEnter.has_value());
            // t=1300 再推 6px -> 15 + 15 + 6 = 36 >= 36 -> 顺利跨出！
            auto crossed = fix.winSm.OnLocalCursorAt(1919.0, 540.0, 6, 0, 1300, 1300);
            EXPECT_TRUE(crossed.sendCrossEnter.has_value());
            EXPECT_EQ(fix.winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        }
    }

    // 109. 校准期夹心内接缝阻尼（轻微越界 < 36*scale 吸收，退回 > 4*scale 清零，推满 >= 36*scale 顺利跨屏）
    void TestCalibrationInternalSandwichSeamDamping()
    {
        PeerProtocol::PeerDisplayDescriptor wMain{};
        wMain.displayKey = "win-main"; wMain.isActive = true; wMain.isPrimary = true;
        wMain.boundsX = 0.0; wMain.boundsY = 0.0; wMain.boundsW = 3840.0; wMain.boundsH = 2160.0;
        wMain.pixelWidth = 3840u; wMain.pixelHeight = 2160u; wMain.scaleFactor = 1.5;
        wMain.orientedWidthMm = 597.0; wMain.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor wRight{};
        wRight.displayKey = "win-right"; wRight.isActive = true;
        wRight.boundsX = 3840.0; wRight.boundsY = 0.0; wRight.boundsW = 1920.0; wRight.boundsH = 1080.0;
        wRight.pixelWidth = 1920u; wRight.pixelHeight = 1080u; wRight.scaleFactor = 1.0;
        wRight.orientedWidthMm = 597.0; wRight.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor macMid{};
        macMid.displayKey = "mac-mid"; macMid.isActive = true; macMid.isPrimary = true;
        macMid.boundsX = 0.0; macMid.boundsY = 0.0; macMid.boundsW = 1512.0; macMid.boundsH = 982.0;
        macMid.pixelWidth = 3024u; macMid.pixelHeight = 1964u; macMid.scaleFactor = 2.0;
        macMid.orientedWidthMm = 345.0; macMid.orientedHeightMm = 223.0;

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host"; winTopo.os = "windows"; winTopo.activeDisplayCount = 2;
        winTopo.displays = { wMain, wRight };
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1;
        macTopo.displays = { macMid };

        PeerProtocol::UnifiedWorkspaceLayout unified{};
        unified.v = 2; unified.updatedAtMs = 1000; unified.updatedByHostId = "win-host";
        unified.displays = {
            { "win-host", "windows", "Win", "win-main",  "", 0, "Win Main",  false, true,  0, 597.0, 336.0, 3840.0, 2160.0,   0.0, 0.0, "" },
            { "mac-host", "macos",   "Mac", "mac-mid",   "", 0, "Mac Mid",   false, true,  0, 345.0, 223.0, 1512.0,  982.0, 597.0, 0.0, "" },
            { "win-host", "windows", "Win", "win-right", "", 0, "Win Right", false, false, 0, 597.0, 336.0, 1920.0, 1080.0, 942.0, 0.0, "" },
        };

        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{}; cfg.enabled = true; cfg.role = SoftKvm::KvmRole::Controller;
        sm.Configure(cfg, "win-host", "windows");
        sm.UpdateUnifiedContext(true, winTopo, macTopo, unified);
        EXPECT_TRUE(sm.Geometries()[0].isInternalLocalSeam);
        (void)sm.SetCalibrationFreeCross(true, 1000);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);

        // 4K 1.5x -> threshold = 54px, retreatReset = 6px
        // 锚定在主屏内 (3800, 1000)，轻微越界 10px 到 3850 (< 54px) -> 即使单帧总位移 50px，越界仅 10px 必须吸收！
        EXPECT_TRUE(!sm.OnLocalCursorAt(3800.0, 1000.0, 10, 0, 1010, 1010).sendCrossEnter.has_value());
        EXPECT_TRUE(!sm.OnLocalCursorAt(3850.0, 1000.0, 50, 0, 1020, 1020).sendCrossEnter.has_value());
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);
        EXPECT_TRUE(sm.CalibrationEdgeDamping().active);
        EXPECT_TRUE(sm.CalibrationEdgeDamping().isInnerSeam);

        // 再推 30px 到 3880 (overshoot = 40px < 54px) -> 仍吸收
        EXPECT_TRUE(!sm.OnLocalCursorAt(3880.0, 1000.0, 30, 0, 1060, 1060).sendCrossEnter.has_value());
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);

        // 向内退回至 3830 (dPerp = 9px > 6px) -> 清零阻尼状态
        EXPECT_TRUE(!sm.OnLocalCursorAt(3830.0, 1000.0, -50, 0, 1090, 1090).sendCrossEnter.has_value());
        EXPECT_TRUE(!sm.CalibrationEdgeDamping().active);

        // 重新越界：20px (3860) 吸收 -> 再推 34px 到 3894 (overshoot = 54px >= 54px) -> 顺利跨屏至 mac-mid 深落点 40pt
        EXPECT_TRUE(!sm.OnLocalCursorAt(3860.0, 1000.0, 30, 0, 1120, 1120).sendCrossEnter.has_value());
        auto crossFx = sm.OnLocalCursorAt(3894.0, 1000.0, 34, 0, 1160, 1160);
        EXPECT_TRUE(crossFx.sendCrossEnter.has_value());
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledRemoteFocus);
        EXPECT_EQ(crossFx.sendCrossEnter->targetDisplayKey, std::string("mac-mid"));
        EXPECT_NEAR(crossFx.sendCrossEnter->entryX, 40.0, 0.01);
    }

    // 110. 校准期 DPI 感知深落点、180ms 防反弹驻留与退出校准零回归
    void TestCalibrationDeepLanding180MsDwellAndNonCalibrationZeroRegression()
    {
        // (1) CalibrationEntryInsetForEdge 精确验证：4K 1.5x=60, 4K 2.0x=80, macOS Retina=40, 极小屏<=25%
        PeerProtocol::PeerDisplayDescriptor win4k150{};
        win4k150.displayKey = "w4k150"; win4k150.isActive = true;
        win4k150.boundsX = 0.0; win4k150.boundsY = 0.0; win4k150.boundsW = 3840.0; win4k150.boundsH = 2160.0;
        win4k150.pixelWidth = 3840u; win4k150.pixelHeight = 2160u; win4k150.scaleFactor = 1.5;
        win4k150.orientedWidthMm = 597.0; win4k150.orientedHeightMm = 336.0;
        EXPECT_NEAR(SoftKvm::CalibrationEntryInsetForEdge(win4k150, PeerLayout::AdjacencyEdge::Left), 60.0, 1e-6);

        PeerProtocol::PeerDisplayDescriptor win4k200 = win4k150;
        win4k200.displayKey = "w4k200";
        win4k200.scaleFactor = 2.0;
        EXPECT_NEAR(SoftKvm::CalibrationEntryInsetForEdge(win4k200, PeerLayout::AdjacencyEdge::Right), 80.0, 1e-6);

        PeerProtocol::PeerDisplayDescriptor macRetina{};
        macRetina.displayKey = "mac-ret"; macRetina.isActive = true;
        macRetina.boundsX = 0.0; macRetina.boundsY = 0.0; macRetina.boundsW = 1512.0; macRetina.boundsH = 982.0;
        macRetina.pixelWidth = 3024u; macRetina.pixelHeight = 1964u; macRetina.scaleFactor = 2.0;
        macRetina.orientedWidthMm = 345.0; macRetina.orientedHeightMm = 223.0;
        EXPECT_NEAR(SoftKvm::EffectiveCalibrationDpiScale(macRetina), 1.0, 1e-6);
        EXPECT_NEAR(SoftKvm::CalibrationEntryInsetForEdge(macRetina, PeerLayout::AdjacencyEdge::Left), 40.0, 1e-6);

        PeerProtocol::PeerDisplayDescriptor tinyDisp{};
        tinyDisp.displayKey = "tiny"; tinyDisp.isActive = true;
        tinyDisp.boundsX = 0.0; tinyDisp.boundsY = 0.0; tinyDisp.boundsW = 100.0; tinyDisp.boundsH = 100.0;
        tinyDisp.pixelWidth = 100u; tinyDisp.pixelHeight = 100u; tinyDisp.scaleFactor = 1.0;
        EXPECT_NEAR(SoftKvm::CalibrationEntryInsetForEdge(tinyDisp, PeerLayout::AdjacencyEdge::Left), 25.0, 1e-6);

        // (2) MapLocalCrossingToPeerEntry 在校准期与常态输出对比（目标 4K 1.5x -> 60px，目标 4K 2.0x -> 80px，常态 -> 6px）
        {
            PeerProtocol::PeerHostTopology macTopo{};
            macTopo.hostId = "mac-host"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1;
            macTopo.displays = { macRetina };
            PeerProtocol::PeerHostTopology win150Topo{};
            win150Topo.hostId = "win-host"; win150Topo.os = "windows"; win150Topo.activeDisplayCount = 1;
            win150Topo.displays = { win4k150 };
            auto layout150 = PeerLayout::MakeDefaultLayout("mac-host", macRetina, "win-host", win4k150, 1000);
            auto geom150 = SoftKvm::ResolveCrossingGeometry("mac-host", macTopo, &win150Topo, layout150);
            auto const [calX150, calY150] = SoftKvm::MapLocalCrossingToPeerEntry(geom150, 1511.0, 491.0, true);
            auto const [normX150, normY150] = SoftKvm::MapLocalCrossingToPeerEntry(geom150, 1511.0, 491.0, false);
            EXPECT_NEAR(calX150, 60.0, 0.01);
            EXPECT_NEAR(normX150, 6.0, 0.01);
            (void)calY150; (void)normY150;

            PeerProtocol::PeerHostTopology win200Topo{};
            win200Topo.hostId = "win-host"; win200Topo.os = "windows"; win200Topo.activeDisplayCount = 1;
            win200Topo.displays = { win4k200 };
            auto layout200 = PeerLayout::MakeDefaultLayout("mac-host", macRetina, "win-host", win4k200, 1000);
            auto geom200 = SoftKvm::ResolveCrossingGeometry("mac-host", macTopo, &win200Topo, layout200);
            auto const [calX200, calY200] = SoftKvm::MapLocalCrossingToPeerEntry(geom200, 1511.0, 491.0, true);
            EXPECT_NEAR(calX200, 80.0, 0.01);
            (void)calY200;
        }

        // (3) 入站 OnRemoteCrossEnter / OnRemoteCrossLeave 同步钳位至校准深落点 + 180ms 防反弹驻留（4K 1.5x 左缝进入）
        {
            PeerProtocol::PeerHostTopology macTopo{};
            macTopo.hostId = "mac-host"; macTopo.os = "macos"; macTopo.activeDisplayCount = 1;
            macTopo.displays = { macRetina };
            PeerProtocol::PeerHostTopology win150Topo{};
            win150Topo.hostId = "win-host"; win150Topo.os = "windows"; win150Topo.activeDisplayCount = 1;
            win150Topo.displays = { win4k150 };
            auto layout = PeerLayout::MakeDefaultLayout("mac-host", macRetina, "win-host", win4k150, 1000);

            SoftKvm::SoftKvmStateMachine winSm;
            SoftKvm::SoftKvmConfig cfg{}; cfg.enabled = true; cfg.role = SoftKvm::KvmRole::Controller;
            winSm.Configure(cfg, "win-host", "windows");
            winSm.UpdateContext(true, win150Topo, macTopo, layout);
            (void)winSm.SetCalibrationFreeCross(true, 1000);

            // 对端发来 6px 浅落点 -> 入站必须钳位至 60px 且强制武装 BounceGuard！
            SoftKvm::KvmCrossEnterMessage enter{};
            enter.sessionId = 10u;
            enter.fromHostId = "mac-host";
            enter.targetDisplayKey = "w4k150";
            enter.entryX = 6.0;
            enter.entryY = 1080.0;
            enter.tsMs = 5000;
            auto enterFx = winSm.OnRemoteCrossEnter(enter, 5000ULL);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_TRUE(enterFx.warpLocalCursor.has_value());
            EXPECT_NEAR(enterFx.warpLocalCursor->first, 60.0, 0.01);
            EXPECT_TRUE(winSm.BounceGuard().active);

            // 即使在深落点 60px (>= 14px) 触发 spatialCleared=true 后，+108ms / +170ms 顶左缘推满 80px (>= 54px) 仍必须被 180ms 硬驻留拦截！
            EXPECT_TRUE(!winSm.OnLocalCursorAt(60.0, 1080.0, 0, 0, 5020, 5020ULL).sendCrossEnter.has_value());
            EXPECT_TRUE(winSm.BounceGuard().spatialCleared);
            auto bounce108 = winSm.OnLocalCursorAt(0.0, 1080.0, -80, 0, 5108, 5108ULL);
            EXPECT_TRUE(!bounce108.sendCrossEnter.has_value());
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);

            // +170ms 顶左缘再推满 80px -> 仍被 180ms 驻留拦截
            auto bounce170 = winSm.OnLocalCursorAt(0.0, 1080.0, -80, 0, 5170, 5170ULL);
            EXPECT_TRUE(!bounce170.sendCrossEnter.has_value());
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);

            // +180ms 顶左缘推满 54px (>= 54px) -> 顺利跨回 Mac（落点为 Mac 右缘内缩 40pt = 1511 - 40 = 1471）
            auto crossBack = winSm.OnLocalCursorAt(0.0, 1080.0, -54, 0, 5180, 5180ULL);
            EXPECT_TRUE(crossBack.sendCrossEnter.has_value());
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_NEAR(crossBack.sendCrossEnter->entryX, 1511.0 - 40.0, 0.01);

            // OnRemoteCrossLeave 返回 4K 1.5x 时同样钳位至 60px 并武装 180ms BounceGuard
            SoftKvm::KvmCrossLeaveMessage leave{};
            leave.sessionId = crossBack.sendCrossEnter->sessionId;
            leave.returnDisplayKey = "w4k150";
            leave.returnX = 6.0;
            leave.returnY = 1080.0;
            leave.reason = "edge_return";
            auto leaveFx = winSm.OnRemoteCrossLeave(leave, 6000ULL);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_TRUE(leaveFx.warpLocalCursor.has_value());
            EXPECT_NEAR(leaveFx.warpLocalCursor->first, 60.0, 0.01);
            EXPECT_TRUE(winSm.BounceGuard().active);
            EXPECT_TRUE(!winSm.OnLocalCursorAt(0.0, 1080.0, -80, 0, 6170, 6170ULL).sendCrossEnter.has_value());
            EXPECT_TRUE(winSm.OnLocalCursorAt(0.0, 1080.0, -54, 0, 6180, 6180ULL).sendCrossEnter.has_value());

            // (4) 退出校准后立即恢复常态：3.0px 轻触即跨、6.0px 落点、28ms 驻留零阻力手感
            SoftKvm::KvmCrossLeaveMessage backToWin{};
            backToWin.sessionId = winSm.ActiveSessionId();
            backToWin.returnDisplayKey = "w4k150";
            backToWin.returnX = 6.0;
            backToWin.returnY = 1080.0;
            (void)winSm.OnRemoteCrossLeave(backToWin, 7000ULL);
            (void)winSm.SetCalibrationFreeCross(false, 7100ULL);
            EXPECT_TRUE(!winSm.CalibrationFreeCross());

            // 常态下收到 2px 浅落点 -> 仅钳位至 6.0px（非 60px），且 28ms 驻留后 3.0px 轻触 1px 推力即跨回
            SoftKvm::KvmCrossEnterMessage normEnter{};
            normEnter.sessionId = 30u;
            normEnter.fromHostId = "mac-host";
            normEnter.targetDisplayKey = "w4k150";
            normEnter.entryX = 2.0;
            normEnter.entryY = 1080.0;
            normEnter.tsMs = 8000;
            auto normEnterFx = winSm.OnRemoteCrossEnter(normEnter, 8000ULL);
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_TRUE(normEnterFx.warpLocalCursor.has_value());
            EXPECT_NEAR(normEnterFx.warpLocalCursor->first, 6.0, 0.01);

            // +20ms (< 28ms) 拦截
            EXPECT_TRUE(!winSm.OnLocalCursorAt(3.0, 1080.0, -2, 0, 8020, 8020ULL).sendCrossEnter.has_value());
            // 先内移 20px 清空间门控，然后在 +30ms (>= 28ms) 距左缘 3.0px 轻推 -2px -> 立即跨出且落点为 6.0pt！
            EXPECT_TRUE(!winSm.OnLocalCursorAt(25.0, 1080.0, 20, 0, 8025, 8025ULL).sendCrossEnter.has_value());
            auto normCross = winSm.OnLocalCursorAt(3.0, 1080.0, -2, 0, 8035, 8035ULL);
            EXPECT_TRUE(normCross.sendCrossEnter.has_value());
            EXPECT_EQ(winSm.State(), SoftKvm::KvmState::PooledRemoteFocus);
            EXPECT_NEAR(normCross.sendCrossEnter->entryX, 1511.0 - 6.0, 0.01);
        }
    }

    // 111. 反向三屏夹心 [WinLeft] <-> [MacMid] <-> [WinRight] 越屏防护：
    //      异构 PPI 溢出段物理挡墙 (Scheme A)、内接缝免 12px 死区、共线 ±3px 零串扰、28ms 共线反向驻留护盾与真相邻直通
    void TestReverseSandwichBezelWallInnerCornerAndColinearShield()
    {
        PeerProtocol::PeerDisplayDescriptor winLeft{};
        winLeft.displayKey = "win-left"; winLeft.isActive = true; winLeft.isPrimary = true;
        winLeft.boundsX = 0.0; winLeft.boundsY = 0.0; winLeft.boundsW = 1440.0; winLeft.boundsH = 2560.0;
        winLeft.orientedWidthMm = 340.2; winLeft.orientedHeightMm = 599.3;

        PeerProtocol::PeerDisplayDescriptor winRight{};
        winRight.displayKey = "win-right"; winRight.isActive = true;
        winRight.boundsX = 1440.0; winRight.boundsY = 808.0; winRight.boundsW = 1512.0; winRight.boundsH = 982.0;
        winRight.orientedWidthMm = 301.2; winRight.orientedHeightMm = 195.6;

        PeerProtocol::PeerDisplayDescriptor macMid{};
        macMid.displayKey = "mac-mid"; macMid.isActive = true; macMid.isPrimary = true;
        macMid.boundsX = 0.0; macMid.boundsY = 0.0; macMid.boundsW = 1920.0; macMid.boundsH = 1080.0;
        macMid.orientedWidthMm = 597.0; macMid.orientedHeightMm = 336.0;

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host"; winTopo.hostName = "Win"; winTopo.os = "windows";
        winTopo.activeDisplayCount = 2; winTopo.displays = { winLeft, winRight };

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host"; macTopo.hostName = "Mac"; macTopo.os = "macos";
        macTopo.activeDisplayCount = 1; macTopo.displays = { macMid };

        PeerProtocol::UnifiedWorkspaceLayout unified{};
        unified.v = 2; unified.updatedAtMs = 1000; unified.updatedByHostId = "win-host";
        unified.displays = {
            { "win-host", "windows", "Win", "win-left",  "", 0, "Win Left",  false, true,  90, 340.2, 599.3, 1440.0, 2560.0,  266.1, 547.7, "" },
            { "mac-host", "macos",   "Mac", "mac-mid",   "", 0, "Mac Mid",   false, true,   0, 597.0, 336.0, 1920.0, 1080.0,  604.3, 618.5, "" },
            { "win-host", "windows", "Win", "win-right", "", 0, "Win Right", false, false,  0, 301.2, 195.6, 1512.0,  982.0, 1202.4, 754.1, "" },
        };

        // 1) 漏洞 ①：低于中间屏物理底边的异构 PPI 溢出段 (Y = 1760 > 1737.7) 向右推 -> 钳位在 win-left 右边框 x=1439，不跳过 Mac
        {
            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{}; cfg.enabled = true; cfg.role = SoftKvm::KvmRole::Controller;
            sm.Configure(cfg, "win-host", "windows");
            sm.UpdateUnifiedContext(true, winTopo, macTopo, unified);
            EXPECT_EQ(sm.Geometries().size(), 2u);
            (void)sm.ToggleCrossingMode(1000);

            (void)sm.OnLocalCursorAt(1428.0, 1760.0, 5, 0, 1010, 1010ULL);
            auto blockedFx = sm.OnLocalCursorAt(1446.0, 1762.0, 18, 2, 1020, 1020ULL);
            EXPECT_TRUE(!blockedFx.sendCrossEnter.has_value());
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);
            EXPECT_TRUE(blockedFx.clampLocalCursor.has_value());
            EXPECT_NEAR(blockedFx.clampLocalCursor->first, 1439.0, 0.01);
            EXPECT_NEAR(blockedFx.clampLocalCursor->second, 1762.0, 0.01);

            // 沿边框上滑进入物理重叠区 (Y=1735 钳位至 (1439, 1735)，下一帧 Y=1732 交点 crossY=1734.5 <= 1737.7) -> 立即跨入 mac-mid 左缘
            auto slideOnWallFx = sm.OnLocalCursorAt(1442.0, 1735.0, 3, -27, 1028, 1028ULL);
            EXPECT_TRUE(!slideOnWallFx.sendCrossEnter.has_value());
            EXPECT_TRUE(slideOnWallFx.clampLocalCursor.has_value());
            EXPECT_NEAR(slideOnWallFx.clampLocalCursor->first, 1439.0, 0.01);
            EXPECT_NEAR(slideOnWallFx.clampLocalCursor->second, 1735.0, 0.01);

            auto crossFx = sm.OnLocalCursorAt(1445.0, 1732.0, 6, -3, 1035, 1035ULL);
            EXPECT_TRUE(crossFx.sendCrossEnter.has_value());
            EXPECT_EQ(crossFx.sendCrossEnter->targetDisplayKey, std::string("mac-mid"));
            EXPECT_TRUE(crossFx.sendCrossEnter->entryX < 20.0);
        }

        // 2) 漏洞 ②：右屏左上角 Y=812 (< 820) 与左下角 Y=1788 (> 1778) 向左推 -> 0 死区直接跨入 mac-mid 右缘
        for (double cornerY : { 808.5, 815.0, 1785.0, 1789.0 })
        {
            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{}; cfg.enabled = true; cfg.role = SoftKvm::KvmRole::Controller;
            sm.Configure(cfg, "win-host", "windows");
            sm.UpdateUnifiedContext(true, winTopo, macTopo, unified);
            (void)sm.ToggleCrossingMode(2000);

            (void)sm.OnLocalCursorAt(1446.0, cornerY, -2, 0, 2010, 2010ULL);
            auto fx = sm.OnLocalCursorAt(1438.0, cornerY, -8, 0, 2040, 2040ULL);
            EXPECT_TRUE(fx.sendCrossEnter.has_value());
            EXPECT_EQ(fx.sendCrossEnter->targetDisplayKey, std::string("mac-mid"));
            EXPECT_TRUE(fx.sendCrossEnter->entryX > 1900.0);
        }

        // 3) 漏洞 ③：共线 x=1440 左屏 x=1438.5 向左回拉 (-5, 0) 绝不误触发右屏左缝；
        //            刚跨回左屏 8ms (<28ms) 内共线对侧驻留护盾拦截对侧误触发
        {
            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{}; cfg.enabled = true; cfg.role = SoftKvm::KvmRole::Controller;
            sm.Configure(cfg, "win-host", "windows");
            sm.UpdateUnifiedContext(true, winTopo, macTopo, unified);
            (void)sm.ToggleCrossingMode(3000);

            (void)sm.OnLocalCursorAt(1439.2, 1200.0, -1, 0, 3010, 3010ULL);
            auto pullLeft = sm.OnLocalCursorAt(1438.5, 1200.0, -5, 0, 3050, 3050ULL);
            EXPECT_TRUE(!pullLeft.sendCrossEnter.has_value());
            EXPECT_TRUE(!pullLeft.clampLocalCursor.has_value());

            SoftKvm::KvmCrossEnterMessage enterLeft{};
            enterLeft.sessionId = 77u;
            enterLeft.fromHostId = "mac-host";
            enterLeft.targetDisplayKey = "win-left";
            enterLeft.entryX = 1434.0;
            enterLeft.entryY = 1280.0;
            enterLeft.tsMs = 4000;
            enterLeft.unifiedTsUs = 4000000LL;
            enterLeft.leaseOwnerHostId = "win-host";
            (void)sm.OnRemoteCrossEnter(enterLeft, 4000ULL);
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);

            // +8ms 即使出现右屏 (1441 -> 1433, dx=-8) 的旧管道轨迹，28ms 共线对侧护盾也必须拦截
            sm.SyncCursorAnchor(1441.0, 1280.0);
            auto race8ms = sm.OnLocalCursorAt(1433.0, 1280.0, -8, 0, 4008, 4008ULL);
            EXPECT_TRUE(!race8ms.sendCrossEnter.has_value());
            EXPECT_EQ(sm.State(), SoftKvm::KvmState::PooledLocalFocus);
        }

        // 4) 物理上真正相邻的两块同机屏 [WinLeft <-> WinRight <-> Mac] 绝不触发挡墙钳位
        {
            PeerProtocol::UnifiedWorkspaceLayout adjUnified{};
            adjUnified.v = 2; adjUnified.updatedAtMs = 2000; adjUnified.updatedByHostId = "win-host";
            adjUnified.displays = {
                { "win-host", "windows", "Win", "win-left",  "", 0, "Win Left",  false, true,  90, 340.2, 599.3, 1440.0, 2560.0,   0.0,   0.0, "" },
                { "win-host", "windows", "Win", "win-right", "", 0, "Win Right", false, false,  0, 301.2, 195.6, 1512.0,  982.0, 340.2, 200.0, "" },
                { "mac-host", "macos",   "Mac", "mac-mid",   "", 0, "Mac Mid",   false, true,   0, 597.0, 336.0, 1920.0, 1080.0, 641.4, 130.0, "" },
            };
            SoftKvm::SoftKvmStateMachine sm;
            SoftKvm::SoftKvmConfig cfg{}; cfg.enabled = true; cfg.role = SoftKvm::KvmRole::Controller;
            sm.Configure(cfg, "win-host", "windows");
            sm.UpdateUnifiedContext(true, winTopo, macTopo, adjUnified);
            (void)sm.ToggleCrossingMode(5000);

            (void)sm.OnLocalCursorAt(1430.0, 1200.0, 5, 0, 5010, 5010ULL);
            auto adjMove = sm.OnLocalCursorAt(1450.0, 1200.0, 20, 0, 5020, 5020ULL);
            EXPECT_TRUE(!adjMove.sendCrossEnter.has_value());
            EXPECT_TRUE(!adjMove.clampLocalCursor.has_value());
        }
    }
} // namespace

int main()
{
    RunTest("Cross-host raw flag, accumulated scaling, clamps and session fences", TestCrossMouseProtocolAndScaling);
    std::cout << "Running SoftKvmTests...\n";
    RunTest("PeerMessageType 0x30..0x34 byte alignment", TestPeerMessageTypesAligned);
    RunTest("HidKeyMap full bidirectional round-trip & swapCmdCtrl", TestHidKeyMapFullBidirectionalRoundTrip);
    RunTest("KvmInputBatch 8B+12B big-endian & JSON codecs", TestBinaryBatchAndJsonCodecs);
    RunTest("Crossed wheel relay, direction and axis boundaries, timed native v2 packet", TestCrossedWheelRelayAndNativeBatch);
    RunTest("Incoming wheel and trackpad directions, independent persistence and fractional steps", TestIncomingWheelDirections);
    RunTest("Toggle state machine (Landscape Mac <-> Portrait Win)", TestHoldToCrossStateMachineLandscapeMacPortraitWin);
    RunTest("3x Esc, toggle hotkey, coalescer, wheel accumulator, 1500ms watchdog, schtasks", TestCoalescerWheelEscWatchdogAndSchtasks);
    RunTest("Multi-screen UnifiedWorkspaceLayout Soft KVM seam resolution", TestMultiScreenUnifiedWorkspaceSeams);
    RunTest("Continuous Toggle crossing & emergency reclaim reset", TestContinuousCrossingAndAbortReleaseLatch);
    RunTest("Line-segment traversal across internal multi-monitor seam", TestLineSegmentInternalSeamTraversal);
    RunTest("Dual XMI27B3 (isSmartMonitor=true, serialNumber=0) crossing allowed", TestDualSmartMonitorXMI27B3TopologyCrossingAllowed);
    RunTest("ControlledByPeer preemption (0ms trigger + 1.2s idle) & full-edge sandwich", TestControlledByPeerPreemptionAndFullEdgeSandwich);
    RunTest("Desync self-healing (disabled CrossEnter reject & orphan 0x32 reclaim)", TestDesyncSelfHealingOrphanBatchAndDisabledReject);
    RunTest("RemoteInjectQueue move coalescing, FIFO order & session fencing", TestRemoteInjectQueueCoalescingAndSessionFencing);
    RunTest("Role config JSON round-trip & legacy backward compat", TestRoleConfigJsonRoundTripAndBackwardCompat);
    RunTest("0x34 role_sync codec optional fields", TestRoleSyncControlSyncCodec);
    RunTest("ResolveKvmRoleSync deterministic LWW", TestResolveKvmRoleSyncLww);
    RunTest("Role gating state machine (Controlled no-cross / Controller reject)", TestRoleGatingStateMachine);
    RunTest("RemoteInjectQueue earliest enqueueUs & move coalescing metrics", TestRemoteInjectQueueEnqueueUsAndMoveMetrics);
    RunTest("LatencyHistogram & KvmSessionTelemetryWindow percentiles & summary", TestLatencyHistogramAndTelemetryWindow);
    RunTest("Pure-move gap isolation & active stall boundary telemetry", TestPureMoveGapAndStallTelemetry);
    RunTest("V1: High-speed stop zero rebound (<28ms hard dwell)", TestV1HighSpeedStopZeroRebound);
    RunTest("V2: 5 continuous round-trips in 1s without releasing trigger", TestV2FiveRoundTripsInOneSecondContinuousHold);
    RunTest("V3: Shallow 8px crossing + 10px outward push return & inward reset", TestV3ShallowCrossingOutwardPush10PxReturn);
    RunTest("V4: 10,000-frame +-3px jitter zero false cross", TestV4TenThousandFrameJitterZeroFalseCross);
    RunTest("V5: Legacy 2px inbound clamping to 6px & opposite sandwich seam unblocked", TestV5LegacyTwoPxInboundClampingAndOppositeSeamUnblocked);
    RunTest("V6: emergency_reclaim stale sessionId filter & abort release latch", TestV6EmergencyReclaimStaleSessionFilterAndAbortLatch);
    RunTest("V7: SetCalibrationFreeCross free crossing & SyncCursorAnchor", TestV7CalibrationFreeCrossAndSyncCursorAnchor);
    RunTest("V8: Drag seam hysteresis (1px wall, 14px/150ms, 6px inner seam, LBUTTONUP reset)", TestV8DragSeamHysteresisWallAndInnerSandwich);
    RunTest("V9: DragCandidateCache 10x idempotency, top-64 stat cap & LBUTTONUP cleanup", TestV9DragCandidateCacheIdempotencyAndTop64StatCap);
    RunTest("V10: Armed drag badge top-right placement, edge flip & >=12 DIP clearance", TestV10DragBadgeTopRightPlacementAnd12DipClearance);
    RunTest("V11: Deferred source-drag cancellation (Path A/B/C & safety abort)", TestV11DeferredSourceDragCancellationThreePathsAndSafetyAbort);
    RunTest("ResolveUnifiedCrossingGeometries_PortraitNextToLandscape_PreservesExactOverlapSeam", TestResolveUnifiedCrossingGeometriesPortraitNextToLandscapePreservesExactOverlapSeam);
    RunTest("CalibrationEscInterceptor full state machine (down/repeat/up/timeout/passthrough)", TestCalibrationEscInterceptorAllStates);
    RunTest("PortalVisualState multi-seam population (ArmedLocal & ArmedRemoteReturn)", TestPortalVisualStateMultiSeamPopulation);
    RunTest("ControlledByPeer drag return seam hysteresis (1px wall + 14px/150ms)", TestControlledByPeerDragReturnSeamHysteresis);
    RunTest("SuspendedReverseSourceDragCoordinator (Path A/B/C, 30s TTL, 1.5s resume guard)", TestSuspendedReverseSourceDragCoordinator);
    RunTest("ReverseInboundDragCoordinator (pending->active, Path A/B/C, in-flight abort)", TestReverseInboundDragCoordinator);
    RunTest("DragCandidateCache unconfirmed OLE finite retry & terminal latch", TestDragCandidateCacheUnconfirmedRetryAndTerminalLatch);
    RunTest("ReconcileActiveTopology: ControlledByPeer with 0 local active displays reclaims", TestReconcileControlledByPeerZeroLocalDisplays);
    RunTest("ReconcileActiveTopology: CrossedToPeer with 0 peer active displays reclaims", TestReconcileCrossedToPeerZeroPeerDisplays);
    RunTest("ReconcileActiveTopology: CrossedToPeer duplicate physical displays reclaims", TestReconcileCrossedToPeerDuplicatePhysicalDisplays);
    RunTest("ReconcileActiveTopology: CrossedToPeer with 0 local displays stays crossed", TestReconcileCrossedToPeerZeroLocalDisplayStaysCrossed);
    RunTest("OnLocalSwitchedDisplayToPeer with 0 local active displays & forceHandoff", TestOnLocalSwitchedDisplayToPeerZeroLocalDisplay);
    RunTest("ReconcileActiveTopology: ArmedLocal with 0 peer active displays downgrades", TestReconcileArmedLocalZeroPeerDisplays);
    RunTest("P1-1: Entry gate blocks duplicate physical display & OnRemoteCrossLeave", TestP1_1EntryGateBlocksDuplicatePhysicalDisplay);
    RunTest("P1-2: Pending switch-focus handoff 3s window, expiry & local-recovery cancel", TestP1_2PendingSwitchFocusHandoffWindow);
    RunTest("P0-A: ApplyPeerModifierMap Win<->Win/Mac<->Mac passthrough vs cross-OS swap", TestApplyPeerModifierMapHomogeneousAndHeterogeneous);
    RunTest("P0-B: SecureDesktopEscapeDetector & OnControlledDesktopInaccessible (zero (0,0) warp)", TestSecureDesktopEscapeDetectorAndSafeReclaim);
    RunTest("P0-C: BuildElevatedTaskXmlUtf8 battery flags & XML entity escaping", TestBuildElevatedTaskXmlUtf8BatteriesAndEscaping);
    RunTest("Toggle hotkey validation, matching, formatting & legacy migration", TestToggleHotkeyValidationAndLegacyConfigMigration);
    RunTest("P0-E2: Slow-hook recovery queue collapse preserves keys & attenuates moves", TestSlowHookRecoveryQueueCollapseStrategy);
    RunTest("Toggle 7-transition state machine (peer lock/unlock, 3xEsc, disconnect) & 0x34 codec", TestToggleStateMachineSevenTransitionsAndControlSyncCodec);
    RunTest("12 DIP corner deadzone & narrow-band edge glow smoothstep/hysteresis/nearest", TestCornerDeadzoneAndNarrowBandEdgeGlow);
    RunTest("Dual edge glow wire, reverse mapping and focus gates", TestDualEdgeGlow);
    RunTest("Seam fade suppresses arrival, allows reversal, exit and a different seam", TestGlowLanding);
    RunTest("AdaptivePollingRateController (3 tiers, 30s cooldown, 150ms idle, extreme) & Coalescer hot-swap", TestAdaptivePollingRateControllerAndCoalescerHotSwap);
    RunTest("LocalSeamWarp::IsSuppressedBySoftKvm(ArmedLocal) == false & cross-seam yield", TestLocalSeamWarpNotSuppressedInArmedLocal);
    RunTest("M7: Explicit peerOs deterministically controls homogeneous/heterogeneous modifier map", TestExplicitPeerOsDeterminesModifierPassthrough);
    RunTest("InputServiceProtocol <-> SoftKvmProtocol constants, toggle policy & HID/InjectOp round-trip", TestInputServiceProtocolAndSoftKvmAlignment);
    RunTest("DesktopSwitchPolicy <-> SecureDesktopEscapeDetector UAC/Winlogon suppression & fallback", TestInputServiceDesktopSwitchPolicyAndSecureDesktopCoordination);
    RunTest("DesktopSwitchPolicy::EvaluateSessionLock <-> SoftKvmStateMachine lock-screen coordination", TestInputServiceSessionLockPolicyAndStateMachineCoordination);
    RunTest("Symmetric v2: Golden Vectors 1-3 byte-exact codecs, v1 compat & 0x01/0x02 timing", TestSymmetricV2GoldenVectorsAndLegacyCompat);
    RunTest("Symmetric v2: PeerClockSync 16-sample min-RTT filter, 3-tier epsilon & unified timeline", TestSymmetricV2PeerClockSyncMinRttFilterAndTimeline);
    RunTest("Symmetric v2: UnifiedEventPrecedence Mac-First, homogeneous hostId & 500x strict total order", TestSymmetricV2UnifiedEventPrecedenceAndStrictTotalOrder);
    RunTest("Rust lease sync preserves drag and reports release mask", TestRustLeaseReconciliation);
    RunTest("Symmetric v2: MotionLeaseArbiter 0ms acquire, RTT preemption, 150ms mutex & drag hold", TestSymmetricV2MotionLeaseArbiterPreemptionAndDragHold);
    RunTest("Symmetric v2: UnifiedKeyMergeQueue 500ms fast-path/co-active & PerSourceKeyTracker OR-Gate", TestSymmetricV2KeyMergeQueueAndPerSourceKeyTracker);
    RunTest("Symmetric v2: Pooled LWW tie, 0x30 Glare convergence, calibration & 2x2 0x2B drag routing", TestSymmetricV2PooledLwwGlareAndFourQuadrantDragRouting);
    RunTest("P0: Sequential return after Win outbound cross never glare-dropped (Mac & Win mouse paths)", TestP0SequentialReturnAfterWinOutboundCrossNeverGlareDropped);
    RunTest("P0: Glare clock-domain safety, S_Mac<S_Win symmetric convergence, causal return & prevSessionId JSON", TestP0GlareClockDomainSafetyAndAsymmetricSidConvergence);
    RunTest("P0: PooledRemoteFocus does not auto-reclaim on orphan 0x32 input (Decision #2)", TestP0PooledRemoteFocusDoesNotAutoReclaimOnOrphanInput);
    RunTest("P1: Purge/enqueue clears stale sid==0 WarpAbsolute while preserving safe release ops", TestP1PurgeZeroSidWarpPreservesSafeReleaseOps);
    RunTest("win-kvm-v3: ParkSnapFilter prevents async parkWarp spike & resets cleanly", TestParkSnapFilterAsyncWarpAndReset);
    RunTest("win-rel-park-fix: ParkSnapFilter guards MouseMoveRel & rearms on stale frames", TestParkSnapFilterRearmAndMouseMoveRelGuard);
    RunTest("win-kvm-v3: ReconcileAutoPool LWW convergence, 3xEsc pause & resume paths", TestReconcileAutoPoolAndEmergencyReclaimPauseResume);
    RunTest("win-kvm-v3: Option A cursor-lock hotkey preserves activeFocusHostId & sessionId", TestOptionACursorLockHotkeyPreservesFocusAndSession);
    RunTest("win-kvm-v3: 0x34 emergency_reclaim initiatorOs/cancelledItems codec & legacy compat", TestEmergencyReclaimWireCodecAndLegacyCompat);
    RunTest("win-kvm-v3: PooledLocalFocus(sid==0) emergency_reclaim accept, merge & notify", TestPooledLocalFocusZeroSidReceivesEmergencyReclaimAndMergesItems);
    RunTest("M5-W1: ParseEdidPhysicalInfo manufactureWeek/manufactureYear parsing & edge cases", TestEdidManufactureWeekYearParsing);
    RunTest("M5-W1: ParkSnapFilter awaitingParkSnap (+2167,-689) discontinuity suppression & micro-moves", TestParkSnapFilterAwaitingParkDiscontinuitySuppression);
    RunTest("M5-W1: StateMachineEffects::parkSourceDisplay propagation on seam crossing", TestStateMachineEffectsParkSourceDisplayPropagation);
    RunTest("M5-W1: ResolveCalibrationExitPoolPlan & ShouldSuppressIncomingPoolSyncDuringAbortCooldown", TestCalibrationExitPoolPlanAndAbortCooldownSuppression);
    RunTest("M5-W1: ReconcileAutoPool auto_pool vs ToggleCrossingMode toggle_on reason separation", TestReconcileAutoPoolAndToggleCrossingModeReasonSeparation);
    RunTest("M5-W1: TickWatchdog watchdog_timeout reason, epoch advance & 5s local focus guard", TestTickWatchdogReasonEpochAndLocalFocusGuard);
    RunTest("M5-W1: auto_pool focus guard interception & symmetric zero-ping-pong convergence", TestAutoPoolFocusGuardInterceptionAndZeroPingPong);
    RunTest("M5-W1: auto_pool focus guard exemptions (headless, toggle_on, lock/secure desktop, expired)", TestAutoPoolFocusGuardExemptions);
    RunTest("M5-W2: Remote brightness hotkey matcher (custom, default F14/F15, strict modifiers, disabled)", TestRemoteBrightnessHotkeyMatcher);
    RunTest("M5-W3: RemoteVolumeKeyTracker state machine (0xAD/0xAE/0xAF, mute repeat suppress, mods, orphan key-up)", TestRemoteVolumeKeyTrackerStateMachine);
    RunTest("M5: ComputeSafeParkPointForMonitorRects outer-bottom-right parking & narrow-screen clamping", TestComputeSafeParkPointForMonitorRects);
    RunTest("M5: ParkSnapFilter 4K fast flick zero drops & zero reverse jump", TestParkSnapFilter4KFastFlickNoReverseJump);
    RunTest("M5: ParkSnapFilter stationary pre-park zero velocity-diff reverse & <=256px landing snap", TestParkSnapFilterStationaryPreParkNoVelocityDiffReverse);
    RunTest("M5: ParkSnapFilter near-center initial point tightens effectiveSnapDist to 32px", TestParkSnapFilterNearCenterInitialPointGuard);
    RunTest("M5: ReturnWarpFence lifecycle, idempotent/out-of-order Ack & ABA-safe Reset", TestReturnWarpFenceLifecycleAndOrdering);
    RunTest("M5: ReturnWarpFence 50ms timeout auto-heal advances AckedSeq to PendingSeq", TestReturnWarpFenceTimeoutAutoHeal);
    RunTest("M5: ReturnWarpFence 3-thread concurrent Arm/Reset/Ack/ShouldBlockHardwareMove stress", TestReturnWarpFenceConcurrentStress);
    RunTest("M5: RemoteInjectQueue returnWarpSeq coalescing inheritance & PurgeStaleSessionOps return", TestRemoteInjectQueueReturnWarpSeqCoalescingAndPurge);
    RunTest("M5-ServiceJump: MouseMoveAbs never marks parked or explodes quadratically", TestM5ServiceAbsMoveNeverMarksParkedOrExplodesQuadratically);
    RunTest("M5-ServiceJump: ParkWarpConfirmationGate epoch lifecycle & pre-park spike baseline preservation", TestM5ParkWarpConfirmationGateEpochLifecycleAndPreParkSpikeBaseline);
    RunTest("M5-ServiceJump: Relayed return drops in-flight rel & pre-warp abs preserving BounceGuard", TestM5RelayedReturnDropsInFlightRelAndPreWarpAbsPreservingBounceGuard);
    RunTest("M5-ServiceJump: ReturnWarp self-healing retry & OS clamp bounds exemption (incl. L-shape)", TestM5ReturnWarpSelfHealingRetryAndOsClampBoundsExemption);
    RunTest("M5-ServiceJump: CrossOutFrameRecorder, park diag threshold decoupling & parkWarpEpoch coalescing", TestM5CrossOutFrameRecorderAndParkDiagThresholds);
    RunTest("W2: ParkSnapFilter ghost seam parallel warp immunity (vertical/horizontal/parkWarp)", TestParkSnapFilterGhostSeamParallelWarpImmunity);
    RunTest("W2: CheckSeamCrossing & drag hysteresis #23645 parallel jump anti-pollution", TestCheckSeamCrossingAndDragHysteresisParallelJumpAntiPollution);
    RunTest("W2: EntryBounceGuard internal ghost display escape recovery & pullback safety", TestEntryBounceGuardInternalGhostDisplayEscapeRecovery);
    RunTest("W2: Symmetric v2 cross-enter Path A returns active crossed drag & 500ms grace", TestSymmetricV2CrossEnterPathAReturnsActiveCrossedDrag);
    RunTest("WinSym: Locked + 0 peer active displays rejects OnRemoteCrossEnter (v1/v2/disconnected)", TestOnRemoteCrossEnterLockedZeroPeerDisplayRejects);
    RunTest("WinSym: PooledRemoteFocus + 0 peer active displays converges directly to Locked", TestOnRemoteCrossEnterPooledRemoteFocusZeroPeerDisplayConverges);
    RunTest("WinSym: Locked + initialized 0 local active displays rejects OnRemoteCrossEnter", TestOnRemoteCrossEnterLockedZeroLocalDisplayRejects);
    RunTest("WinSym: ReconcileActiveTopology PooledCursorLocked exemption & reason separation", TestReconcilePooledCursorLockedTopologyGates);
    RunTest("anti-hijack: concurrent auto_pool 3ms race, senderIdleMs zero ping-pong, 3xEsc pause & clock alignment", TestAntiHijackConcurrentAutoPoolActivityZeroPingPongAndClockAlignment);
    RunTest("anti-hijack: abort_safety calibration exit no auto-reentry & local focus guard against hijack", TestAntiHijackCalibrationAbortExitNoReentryOrHijack);
    RunTest("anti-hijack: ShouldSuppressCrossingHud never suppresses HUD in PooledRemoteFocus", TestAntiHijackShouldSuppressCrossingHudPolicy);
    RunTest("anti-hijack: topology & seam gates before PooledRemoteFocus (with headless exemption)", TestAntiHijackTopologyAndSeamGatesBeforeRemoteFocus);
    RunTest("anti-hijack: PooledRemoteFocus + PooledCursorLocked 3xEsc 100% escape", TestAntiHijackPooledRemoteFocusCursorLockedTripleEscEscape);
    RunTest("Calibration edge damping wall: blue-zone hover 0 false cross, 1x/1.5x/2x push thresholds, 4 DIP retreat & 250ms window", TestCalibrationEdgeDampingWallBlueZoneAndDpiThresholds);
    RunTest("Calibration internal sandwich seam damping (4K 1.5x absorb, retreat reset & full push cross)", TestCalibrationInternalSandwichSeamDamping);
    RunTest("Calibration DPI deep landing (60/80/40/25%), 180ms bounce dwell & non-calibration zero regression", TestCalibrationDeepLanding180MsDwellAndNonCalibrationZeroRegression);
    RunTest("Reverse sandwich bezel wall (Scheme A), inner corner exemption & co-linear shield", TestReverseSandwichBezelWallInnerCornerAndColinearShield);

    std::cout << "SoftKvmTests summary: " << g_passed << " passed, " << g_failed << " failed.\n";
    return g_failed == 0 ? 0 : 1;
}
