#include "HidKeyMap.h"
#include "PeerLayout.h"
#include "PeerProtocol.h"
#include "SoftKvmProtocol.h"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <set>
#include <string>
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

        // swapCmdCtrl 双向对称转换
        EXPECT_EQ(SoftKvm::ApplySwapCmdCtrl(0xE3, true), 0x00E0u);
        EXPECT_EQ(SoftKvm::ApplySwapCmdCtrl(0xE0, true), 0x00E3u);
        EXPECT_EQ(SoftKvm::ApplySwapCmdCtrl(0xE7, true), 0x00E4u);
        EXPECT_EQ(SoftKvm::ApplySwapCmdCtrl(0xE4, true), 0x00E7u);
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
        SoftKvm::KvmInputBatch keepalive{ 99, SoftKvm::kBatchFlagKeepalive, {} };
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
        SoftKvm::KvmCrossEnterMessage enter{ 42, "win-host", "mac-disp-1", 2.0, 842.5, true, 1765757000000LL };
        auto enterDec = SoftKvm::ParseKvmCrossEnter(SoftKvm::SerializeKvmCrossEnter(enter));
        EXPECT_TRUE(enterDec.has_value() && *enterDec == enter);

        SoftKvm::KvmCrossLeaveMessage leave{ 42, "win-disp-1", 2557.0, 612.0, "edge_return" };
        auto leaveDec = SoftKvm::ParseKvmCrossLeave(SoftKvm::SerializeKvmCrossLeave(leave));
        EXPECT_TRUE(leaveDec.has_value() && *leaveDec == leave);

        SoftKvm::KvmKeyUpSweepMessage sweep{ 42, "transition" };
        auto sweepDec = SoftKvm::ParseKvmKeyUpSweep(SoftKvm::SerializeKvmKeyUpSweep(sweep));
        EXPECT_TRUE(sweepDec.has_value() && *sweepDec == sweep);

        SoftKvm::KvmControlSyncMessage sync{ 42, "emergency_reclaim", "" };
        auto syncDec = SoftKvm::ParseKvmControlSync(SoftKvm::SerializeKvmControlSync(sync));
        EXPECT_TRUE(syncDec.has_value() && *syncDec == sync);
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
        winSm.Configure(cfg, "win-host");
        winSm.UpdateContext(true, winTopo, macTopo, layout);

        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(winSm.Geometry().valid);
        EXPECT_EQ(winSm.Geometry().localExitEdge, PeerLayout::AdjacencyEdge::Left);

        // (a) Locked 状态下贴左边缘绝不跨屏（0% 误触）
        auto lockedMove = winSm.OnLocalCursorAt(0.0, 1920.0, -5, 0, 1000);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(!lockedMove.sendCrossEnter.has_value());

        // (b) 按住跨屏键 -> ArmedLocal，点亮 Jade 光环 + 2pt 边缝
        auto armed = winSm.OnLocalTriggerHeldChanged(true, 1010);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(armed.updatePortalVisual.has_value());
        EXPECT_EQ(armed.updatePortalVisual->mode, SoftKvm::PortalVisualMode::ArmedJade);
        EXPECT_TRUE(armed.updatePortalVisual->showEdgeSeam);
        EXPECT_EQ(armed.updatePortalVisual->seamEdge, PeerLayout::AdjacencyEdge::Left);

        // 重叠边缝外（竖屏最顶部 y=50，处于 Mac 物理高度之上）不跨屏
        auto outOfSeam = winSm.OnLocalCursorAt(0.0, 50.0, -5, 0, 1020);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(!outOfSeam.sendCrossEnter.has_value());

        // 重叠边缝正中（竖屏 y=1920 -> 物理 298.5mm -> Mac p_mm = 298.5 - 130.5 = 168mm -> Mac y = 720）
        auto entered = winSm.OnLocalCursorAt(0.0, 1920.0, -4, 0, 1030);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(entered.setLocalCursorLocked.has_value() && *entered.setLocalCursorLocked);
        EXPECT_TRUE(entered.sendCrossEnter.has_value());
        EXPECT_EQ(entered.sendCrossEnter->targetDisplayKey, "mac-disp-1");
        // 从 Win 左边跨入 Mac 右边：entryX 内缩 2 单位 -> 2560 - 1 - 2 = 2557.0
        EXPECT_NEAR(entered.sendCrossEnter->entryX, 2557.0, 0.5);
        EXPECT_NEAR(entered.sendCrossEnter->entryY, 720.0, 1.5);

        // 跨屏中松开触发键保持 CrossedToPeer
        auto releaseWhileCrossed = winSm.OnLocalTriggerHeldChanged(false, 1050);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(!winSm.CrossingArmedOnRemote());
        EXPECT_TRUE(!releaseWhileCrossed.setLocalCursorLocked.has_value());

        // 再次按住触发键 -> 通知对端亮起返回光环
        winSm.OnLocalTriggerHeldChanged(true, 1080);
        EXPECT_TRUE(winSm.CrossingArmedOnRemote());

        // 收到对端 0x31 KvmCrossLeave -> 回到 Locked 并解锁本机光标、定位回返回坐标
        SoftKvm::KvmCrossLeaveMessage backMsg{ entered.sendCrossEnter->sessionId, "win-disp-1", 2.0, 1920.0, "edge_return" };
        auto left = winSm.OnRemoteCrossLeave(backMsg);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(left.setLocalCursorLocked.has_value() && !(*left.setLocalCursorLocked));
        EXPECT_TRUE(left.warpLocalCursor.has_value());
        EXPECT_NEAR(left.warpLocalCursor->first, 2.0, 0.1);
        EXPECT_NEAR(left.warpLocalCursor->second, 1920.0, 0.1);

        // (c) 对端无活跃屏（peerTopology.activeDisplayCount == 0）-> BlockedNoPeerDisplay，禁止滑入黑屏！
        PeerProtocol::PeerHostTopology darkMacTopo = macTopo;
        darkMacTopo.activeDisplayCount = 0;
        darkMacTopo.displays[0].isActive = false;
        winSm.UpdateContext(true, winTopo, darkMacTopo, layout);
        auto blocked = winSm.OnLocalTriggerHeldChanged(true, 2000);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::BlockedNoPeerDisplay);
        EXPECT_TRUE(blocked.updatePortalVisual.has_value());
        EXPECT_EQ(blocked.updatePortalVisual->mode, SoftKvm::PortalVisualMode::BlockedEmber);
        EXPECT_TRUE(!blocked.updatePortalVisual->showEdgeSeam);
        auto blockedMove = winSm.OnLocalCursorAt(0.0, 1920.0, -10, 0, 2010);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::BlockedNoPeerDisplay);
        EXPECT_TRUE(!blockedMove.sendCrossEnter.has_value());
        winSm.OnLocalTriggerHeldChanged(false, 2020);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);

        // (d) Windows 受控端 (ControlledByPeer) 场景：Mac 控 Win，按住跨屏键推回左边缘返回 Mac
        winSm.UpdateContext(true, winTopo, macTopo, layout);
        SoftKvm::KvmCrossEnterMessage fromMac{ 77, "mac-host", "win-disp-1", 2.0, 1920.0, true, 3000 };
        auto recvEnter = winSm.OnRemoteCrossEnter(fromMac, 3000);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::ControlledByPeer);
        EXPECT_TRUE(recvEnter.runLocalKeyUpSweep);
        EXPECT_TRUE(recvEnter.warpLocalCursor.has_value());

        // 未带 crossingArmedOnRemote 时推左边缘不返回
        auto stayBatch = SoftKvm::KvmInputBatch{ 77, SoftKvm::kBatchFlagSwapCmdCtrl, {} };
        winSm.OnRemoteInputBatch(stayBatch, 3100);
        auto noRet = winSm.OnLocalCursorAt(0.0, 1920.0, -5, 0, 3110);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::ControlledByPeer);
        EXPECT_TRUE(!noRet.sendCrossLeave.has_value());

        // 带 crossingArmedOnRemote 时点亮返程光环与 2pt 边缝，推左边缘发 0x31 返回 + Key-Up Sweep
        auto armBatch = SoftKvm::KvmInputBatch{ 77, SoftKvm::kBatchFlagSwapCmdCtrl | SoftKvm::kBatchFlagCrossingArmedOnRemote, {} };
        auto armedFx = winSm.OnRemoteInputBatch(armBatch, 3200);
        EXPECT_TRUE(armedFx.updatePortalVisual.has_value());
        EXPECT_EQ(armedFx.updatePortalVisual->mode, SoftKvm::PortalVisualMode::ArmedJade);

        auto retFx = winSm.OnLocalCursorAt(0.0, 1920.0, -5, 0, 3220);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(retFx.runLocalKeyUpSweep);
        EXPECT_TRUE(retFx.sendCrossLeave.has_value());
        EXPECT_EQ(retFx.sendCrossLeave->sessionId, 77u);
        EXPECT_EQ(retFx.sendCrossLeave->returnDisplayKey, "mac-disp-1");
        EXPECT_NEAR(retFx.sendCrossLeave->returnX, 2557.0, 0.5);
        EXPECT_NEAR(retFx.sendCrossLeave->returnY, 720.0, 1.5);

        // (e) 受控端 450ms 看门狗超时自动退出 + Key-Up Sweep
        winSm.OnRemoteCrossEnter(fromMac, 4000);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::ControlledByPeer);
        auto wdOk = winSm.TickWatchdog(4450);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::ControlledByPeer);
        EXPECT_TRUE(!wdOk.runLocalKeyUpSweep);
        auto wdExpired = winSm.TickWatchdog(4451);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(wdExpired.runLocalKeyUpSweep);

        // (f) 跨出态 3× Esc 紧急收回：解锁本地光标 + 发 0x33 Sweep + 发 0x34 emergency_reclaim
        winSm.OnLocalTriggerHeldChanged(true, 5000);
        winSm.OnLocalCursorAt(0.0, 1920.0, -4, 0, 5010);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::CrossedToPeer);
        auto reclaimFx = winSm.OnEmergencyReclaim();
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(reclaimFx.setLocalCursorLocked.has_value() && !(*reclaimFx.setLocalCursorLocked));
        EXPECT_TRUE(reclaimFx.sendKeyUpSweep.has_value());
        EXPECT_TRUE(reclaimFx.sendControlSync.has_value());
        EXPECT_EQ(reclaimFx.sendControlSync->action, "emergency_reclaim");

        // (g) SoftKvmConfig JSON 持久化往返
        SoftKvm::SoftKvmConfig customCfg{};
        customCfg.enabled = true;
        customCfg.triggerPreset = SoftKvm::TriggerPreset::Custom;
        customCfg.customModMask = SoftKvm::kTriggerModCtrl | SoftKvm::kTriggerModAlt;
        customCfg.customVk = 0x20;
        customCfg.swapCmdCtrl = false;
        customCfg.followFocusOnInputSwitch = true;
        auto parsedCfg = SoftKvm::ParseSoftKvmConfigJson(SoftKvm::SerializeSoftKvmConfigJson(customCfg));
        EXPECT_TRUE(parsedCfg.has_value() && *parsedCfg == customCfg);
    }

    // 5. 3× Esc (800ms) 紧急收回 + Trigger 预设评估 + 2.5ms 合并器 + 滚轮亚格累积器 + 450ms 看门狗 + schtasks 安全转义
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

        // Trigger 预设检测
        SoftKvm::SoftKvmConfig cfg{};
        SoftKvm::HeldTriggerInputs in{};
        cfg.triggerPreset = SoftKvm::TriggerPreset::CtrlAlt;
        in.leftCtrl = true;
        EXPECT_TRUE(!SoftKvm::IsTriggerHeld(cfg, in));
        in.leftAlt = true;
        EXPECT_TRUE(SoftKvm::IsTriggerHeld(cfg, in));

        cfg.triggerPreset = SoftKvm::TriggerPreset::RightAlt;
        EXPECT_TRUE(!SoftKvm::IsTriggerHeld(cfg, in));
        in.rightAlt = true;
        EXPECT_TRUE(SoftKvm::IsTriggerHeld(cfg, in));

        cfg.triggerPreset = SoftKvm::TriggerPreset::MouseSideButton;
        EXPECT_TRUE(!SoftKvm::IsTriggerHeld(cfg, in));
        in.mouseX1 = true;
        EXPECT_TRUE(SoftKvm::IsTriggerHeld(cfg, in));

        cfg.triggerPreset = SoftKvm::TriggerPreset::Custom;
        cfg.customModMask = SoftKvm::kTriggerModCtrl | SoftKvm::kTriggerModShift;
        cfg.customVk = 0x58; // 'X'
        in.leftShift = true;
        EXPECT_TRUE(!SoftKvm::IsTriggerHeld(cfg, in));
        in.extraHeldVk = 0x58;
        EXPECT_TRUE(SoftKvm::IsTriggerHeld(cfg, in));

        // 2.5ms 鼠标增量合并器
        SoftKvm::MouseDeltaCoalescer coalescer;
        coalescer.AddDelta(3, -2, 10000);
        coalescer.AddDelta(5, 4, 11000);
        EXPECT_TRUE(!coalescer.ShouldFlush(12499));
        EXPECT_TRUE(coalescer.ShouldFlush(12500));
        auto flushed = coalescer.Flush();
        EXPECT_TRUE(flushed.has_value());
        EXPECT_EQ(flushed->first, 8);
        EXPECT_EQ(flushed->second, 2);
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

        // KeyUpSweepTracker + 450ms 看门狗
        SoftKvm::KeyUpSweepTracker tracker;
        tracker.OnKeyEvent(0x0004, true, 5000);
        tracker.OnKeyEvent(0x00E0, true, 5020);
        tracker.OnMouseButtonEvent(SoftKvm::MouseButtonCode::Left, true, 5030);
        EXPECT_TRUE(!tracker.IsWatchdogExpired(5480, true));
        EXPECT_TRUE(tracker.IsWatchdogExpired(5481, true));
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
            { "win-1", "windows", "Win", "win-builtin", "", 0, "Win Builtin", true, true, 0, 300.0, 200.0, 1920.0, 1080.0, 0.0, 0.0 },
            { "win-1", "windows", "Win", "win-portrait", "", 0, "Win Portrait", false, false, 90, 336.0, 597.0, 1440.0, 2560.0, 300.0, -200.0 },
            { "mac-1", "macos", "Mac", "mac-builtin", "", 0, "Mac Builtin", true, false, 0, 300.0, 200.0, 1512.0, 982.0, 0.0, -200.0 },
            { "mac-1", "macos", "Mac", "mac-landscape", "", 0, "Mac Landscape", false, true, 0, 597.0, 336.0, 2560.0, 1440.0, 636.0, -70.0 },
        };

        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        sm.Configure(cfg, "win-1");
        sm.UpdateUnifiedContext(true, winTopo, macTopo, unified);
        // 至少解析出 2 条跨主机边缝：win-builtin 上缘 <-> mac-builtin 下缘，以及 win-portrait 右缘 <-> mac-landscape 左缘
        EXPECT_TRUE(sm.Geometries().size() >= 2u);

        // 按住触发键并在 Win 竖屏右缘 (x = 1920 + 1440 - 1 = 3359, y = 1280) 向右推进 -> 精确跨入 mac-landscape！
        auto armFx = sm.OnLocalTriggerHeldChanged(true, 100);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
        (void)armFx;

        auto crossFx = sm.OnLocalCursorAt(3359.0, 1280.0, 5, 0, 2000);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(crossFx.sendCrossEnter.has_value());
        EXPECT_EQ(crossFx.sendCrossEnter->targetDisplayKey, "mac-landscape");
    }
} // namespace

int main()
{
    std::cout << "Running SoftKvmTests...\n";
    RunTest("PeerMessageType 0x30..0x34 byte alignment", TestPeerMessageTypesAligned);
    RunTest("HidKeyMap full bidirectional round-trip & swapCmdCtrl", TestHidKeyMapFullBidirectionalRoundTrip);
    RunTest("KvmInputBatch 8B+12B big-endian & JSON codecs", TestBinaryBatchAndJsonCodecs);
    RunTest("Hold-to-Cross state machine (Landscape Mac <-> Portrait Win)", TestHoldToCrossStateMachineLandscapeMacPortraitWin);
    RunTest("3x Esc, triggers, 2.5ms coalescer, wheel accumulator, 450ms watchdog, schtasks", TestCoalescerWheelEscWatchdogAndSchtasks);
    RunTest("Multi-screen UnifiedWorkspaceLayout Soft KVM seam resolution", TestMultiScreenUnifiedWorkspaceSeams);

    std::cout << "SoftKvmTests summary: " << g_passed << " passed, " << g_failed << " failed.\n";
    return g_failed == 0 ? 0 : 1;
}
