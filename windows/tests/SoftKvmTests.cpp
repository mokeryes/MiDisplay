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

        SoftKvm::KvmControlSyncMessage sync{ 42, "emergency_reclaim", "", "", 0 };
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
        EXPECT_TRUE(winSm.RequireTriggerReleaseAfterReturn());
        EXPECT_TRUE(left.setLocalCursorLocked.has_value() && !(*left.setLocalCursorLocked));
        EXPECT_TRUE(left.warpLocalCursor.has_value());
        EXPECT_NEAR(left.warpLocalCursor->first, 2.0, 0.1);
        EXPECT_NEAR(left.warpLocalCursor->second, 1920.0, 0.1);

        // 返回后松开触发键，解除返回边沿锁存
        winSm.OnLocalTriggerHeldChanged(false, 1100);
        EXPECT_TRUE(!winSm.RequireTriggerReleaseAfterReturn());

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
        winSm.OnAbortOrDisconnect("role_changed");
        cfg.role = SoftKvm::KvmRole::Controlled;
        winSm.Configure(cfg, "win-host");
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

        // (e) 受控端 1500ms 看门狗超时自动退出 + Key-Up Sweep + 回发 0x34 emergency_reclaim 解锁主控端
        winSm.OnRemoteCrossEnter(fromMac, 4000);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::ControlledByPeer);
        auto wdOk = winSm.TickWatchdog(5500);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::ControlledByPeer);
        EXPECT_TRUE(!wdOk.runLocalKeyUpSweep);
        auto wdExpired = winSm.TickWatchdog(5501);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(wdExpired.runLocalKeyUpSweep);
        EXPECT_TRUE(wdExpired.sendControlSync.has_value());
        EXPECT_EQ(wdExpired.sendControlSync->sessionId, 77u);
        EXPECT_EQ(wdExpired.sendControlSync->action, "emergency_reclaim");

        // (f) 跨出态 3× Esc 紧急收回：解锁本地光标 + 发 0x33 Sweep + 发 0x34 emergency_reclaim（切回主控角色）
        cfg.role = SoftKvm::KvmRole::Controller;
        winSm.Configure(cfg, "win-host");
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

        // 前沿即时 2.5ms 鼠标增量合并器：首包 0ms 即发，窗口内高频位移累加至到期再吐出
        SoftKvm::MouseDeltaCoalescer coalescer;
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
            { "win-1", "windows", "Win", "win-builtin", "", 0, "Win Builtin", true, true, 0, 300.0, 200.0, 1920.0, 1080.0, 0.0, 0.0 },
            { "win-1", "windows", "Win", "win-portrait", "", 0, "Win Portrait", false, false, 90, 336.0, 597.0, 1440.0, 2560.0, 300.0, -200.0 },
            { "mac-1", "macos", "Mac", "mac-builtin", "", 0, "Mac Builtin", true, false, 0, 300.0, 200.0, 1512.0, 982.0, 0.0, -200.0 },
            { "mac-1", "macos", "Mac", "mac-landscape", "", 0, "Mac Landscape", false, true, 0, 597.0, 336.0, 2560.0, 1440.0, 636.0, -70.0 },
        };

        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.role = SoftKvm::KvmRole::Controller;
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

    // 7. Wave 6 Fix 2: 跨出与跨回双边沿锁存（Edge-Latch）回归测试
    void TestEdgeLatchOnCrossAndReturn()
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

        // 按住触发键并跨出至 Mac
        sm.OnLocalTriggerHeldChanged(true, 100);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
        auto crossFx = sm.OnLocalCursorAt(1919.0, 540.0, 6, 0, 110);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(crossFx.sendCrossEnter.has_value());
        EXPECT_TRUE(sm.RequireTriggerReleaseAfterCross());
        EXPECT_TRUE(!sm.CrossingArmedOnRemote());

        // 跨屏后仍按住触发键（含连发）时，CrossingArmedOnRemote 必须保持 false
        sm.OnLocalTriggerHeldChanged(true, 120);
        sm.OnLocalTriggerHeldChanged(true, 150);
        EXPECT_TRUE(!sm.CrossingArmedOnRemote());
        EXPECT_TRUE(sm.RequireTriggerReleaseAfterCross());

        // 松开触发键一次 -> 解除跨出锁存，保持 CrossedToPeer
        sm.OnLocalTriggerHeldChanged(false, 200);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(!sm.RequireTriggerReleaseAfterCross());
        EXPECT_TRUE(!sm.CrossingArmedOnRemote());

        // 再次按住触发键 -> CrossingArmedOnRemote 立刻变为 true
        sm.OnLocalTriggerHeldChanged(true, 250);
        EXPECT_TRUE(sm.CrossingArmedOnRemote());

        // 保持触发键按下期间收到对端 0x31 KvmCrossLeave -> 回到 Locked + Hidden 且锁存返回键
        SoftKvm::KvmCrossLeaveMessage leaveMsg{ crossFx.sendCrossEnter->sessionId, "win-1", 1917.0, 540.0, "edge_return" };
        auto leaveFx = sm.OnRemoteCrossLeave(leaveMsg);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(sm.RequireTriggerReleaseAfterReturn());
        EXPECT_EQ(sm.LastVisual().mode, SoftKvm::PortalVisualMode::Hidden);
        EXPECT_TRUE(leaveFx.setLocalCursorLocked.has_value() && !(*leaveFx.setLocalCursorLocked));

        // 未松开触发键前持续收到 triggerHeld=true，必须保持 Locked + Hidden（绝不立刻弹回 ArmedLocal）
        auto stillHeldFx = sm.OnLocalTriggerHeldChanged(true, 300);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
        EXPECT_EQ(sm.LastVisual().mode, SoftKvm::PortalVisualMode::Hidden);
        EXPECT_TRUE(!stillHeldFx.updatePortalVisual.has_value());

        // 松开触发键 -> 解除返回锁存，保持 Locked
        sm.OnLocalTriggerHeldChanged(false, 350);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(!sm.RequireTriggerReleaseAfterReturn());

        // 再次按下触发键 -> 正常进入 ArmedLocal 并亮起 Jade 光环
        auto rearmFx = sm.OnLocalTriggerHeldChanged(true, 400);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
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
            { "win-host", "windows", "Win", "win-left",  "", 0, "Win Left",  false, true,  0, 597.0, 336.0, 1920.0, 1080.0,    0.0, 0.0 },
            { "mac-host", "macos",   "Mac", "mac-mid",   "", 0, "Mac Mid",   false, true,  0, 597.0, 336.0, 2560.0, 1440.0,  597.0, 0.0 },
            { "win-host", "windows", "Win", "win-right", "", 0, "Win Right", false, false, 0, 597.0, 336.0, 1920.0, 1080.0, 1194.0, 0.0 },
        };

        SoftKvm::SoftKvmStateMachine sm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.role = SoftKvm::KvmRole::Controller;
        sm.Configure(cfg, "win-host");
        sm.UpdateUnifiedContext(true, winTopo, macTopo, unified);
        EXPECT_EQ(sm.Geometries().size(), 2u);

        // (a) 从 Win Screen 1 (x=1910, y=500) 单帧跳过 1920 到达 (x=1935, y=525) -> 线性插值交点 y = 500 + (10/25)*25 = 510 -> Mac y = 510 * (1440/1080) = 680
        sm.OnLocalTriggerHeldChanged(true, 100);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);

        auto preMove = sm.OnLocalCursorAt(1910.0, 500.0, 5, 0, 110);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(!preMove.sendCrossEnter.has_value());

        auto crossRight = sm.OnLocalCursorAt(1935.0, 525.0, 25, 25, 120);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(crossRight.sendCrossEnter.has_value());
        EXPECT_EQ(crossRight.sendCrossEnter->targetDisplayKey, "mac-mid");
        EXPECT_NEAR(crossRight.sendCrossEnter->entryX, 2.0, 0.5);
        EXPECT_NEAR(crossRight.sendCrossEnter->entryY, 680.0, 2.0);

        // 重置回 Locked 后测试反向穿越与防误触
        sm.OnAbortOrDisconnect("reset");
        sm.OnLocalTriggerHeldChanged(false, 200);
        sm.OnLocalTriggerHeldChanged(true, 210);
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

        auto crossLeft = sm.OnLocalCursorAt(1905.0, 525.0, -25, 25, 250);
        EXPECT_EQ(sm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(crossLeft.sendCrossEnter.has_value());
        EXPECT_EQ(crossLeft.sendCrossEnter->targetDisplayKey, "mac-mid");
        EXPECT_NEAR(crossLeft.sendCrossEnter->entryX, 2557.0, 0.5);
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

        auto armFx = sm.OnLocalTriggerHeldChanged(true, 100);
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
            { "mac-host", "macos", "Mac", "mac-built", "APPA04E", 1, "Built-in", true, true, 0, 301.2, 195.6, 1512.0, 982.0, 597.0, 0.0 },
            { "mac-host", "macos", "Mac", "mac-vert", "XMI27B3", 0, "Mi Vert", false, false, 90, 340.2, 599.3, 1440.0, 2560.0, -340.2, -201.8 },
            { "win-host", "windows", "Win", "win-horiz", "XMI27B3", 0, "Mi Horiz", false, true, 0, 597.0, 336.0, 3840.0, 2160.0, 0.0, -140.4 },
        };

        SoftKvm::SoftKvmStateMachine macSm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.role = SoftKvm::KvmRole::Controlled;
        macSm.Configure(cfg, "mac-host");
        macSm.UpdateUnifiedContext(true, macTopo, winTopo, unified);

        // 对端跨入本机并持续发空 keepalive
        SoftKvm::KvmCrossEnterMessage enter{ 51, "win-host", "mac-vert", -200.0, 300.0, true, 1000 };
        macSm.OnRemoteCrossEnter(enter, 1000);
        macSm.OnRemoteInputBatch(SoftKvm::KvmInputBatch{ 51, SoftKvm::kBatchFlagKeepalive, {} }, 1150);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::ControlledByPeer);

        // 被控端严格单向：本机按下穿越快捷键被直接忽略，仍保持 ControlledByPeer，不发 emergency_reclaim
        auto ignoredFx = macSm.OnLocalTriggerHeldChanged(true, 1160);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::ControlledByPeer);
        EXPECT_TRUE(!ignoredFx.sendControlSync.has_value());
        EXPECT_TRUE(!ignoredFx.updatePortalVisual.has_value());
        macSm.OnLocalTriggerHeldChanged(false, 1165);

        // 角色切换为主控：先 OnAbortOrDisconnect("role_changed") 清理，再重载为 Controller
        auto abortFx = macSm.OnAbortOrDisconnect("role_changed");
        EXPECT_TRUE(abortFx.runLocalKeyUpSweep);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::Locked);
        cfg.role = SoftKvm::KvmRole::Controller;
        macSm.Configure(cfg, "mac-host");
        auto preemptFx = macSm.OnLocalTriggerHeldChanged(true, 1170);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::ArmedLocal);
        EXPECT_TRUE(preemptFx.updatePortalVisual.has_value());
        EXPECT_EQ(preemptFx.updatePortalVisual->mode, SoftKvm::PortalVisualMode::ArmedJade);

        // 在竖屏下半悬垂区 Y = 850 从 -15 单帧跨过 x = 0 到 +12 -> 精准进入 win-horiz，不漏穿到 mac-built
        macSm.OnLocalCursorAt(-15.0, 850.0, 5, 0, 1170);
        auto crossFx = macSm.OnLocalCursorAt(12.0, 850.0, 27, 0, 1180);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::CrossedToPeer);
        EXPECT_TRUE(crossFx.sendCrossEnter.has_value());
        EXPECT_EQ(crossFx.sendCrossEnter->targetDisplayKey, "win-horiz");

        // 验证 >= 1200ms 远端仅空 keepalive 时，本机物理点击/按键自动接管（切回被控端角色）
        macSm.OnAbortOrDisconnect("role_changed");
        cfg.role = SoftKvm::KvmRole::Controlled;
        macSm.Configure(cfg, "mac-host");
        macSm.OnRemoteCrossEnter(SoftKvm::KvmCrossEnterMessage{ 66, "win-host", "mac-vert", -100.0, 200.0, true, 2000 }, 2000);
        EXPECT_TRUE(!macSm.OnLocalPhysicalActivityWhileControlled(2500, false).sendControlSync.has_value());
        macSm.OnRemoteInputBatch(SoftKvm::KvmInputBatch{ 66, SoftKvm::kBatchFlagKeepalive, {} }, 3250);
        auto idleFx = macSm.OnLocalPhysicalActivityWhileControlled(3300, false);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(idleFx.sendControlSync.has_value());
        EXPECT_EQ(idleFx.sendControlSync->action, "emergency_reclaim");
    }

    // 11. 双端状态失步强自愈：关闭态拒收 CrossEnter 与 Locked 态收到孤儿 0x32 自动回发 emergency_reclaim
    void TestDesyncSelfHealingOrphanBatchAndDisabledReject()
    {
        SoftKvm::SoftKvmStateMachine winSm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = false;
        winSm.Configure(cfg, "win-host");

        // (a) 受控端未开启时收到 0x30 CrossEnter -> 立即回发 emergency_reclaim 解锁对端
        SoftKvm::KvmCrossEnterMessage enter{ 91, "mac-host", "win-1", 2.0, 720.0, true, 100 };
        auto rejectFx = winSm.OnRemoteCrossEnter(enter, 100);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(rejectFx.sendControlSync.has_value());
        EXPECT_EQ(rejectFx.sendControlSync->sessionId, 91u);
        EXPECT_EQ(rejectFx.sendControlSync->action, "emergency_reclaim");

        // (b) 300ms 宽限期内在途尾包静默忽略，超出 300ms 后若仍收到孤儿 0x32 包则自动回发 emergency_reclaim
        cfg.enabled = true;
        winSm.Configure(cfg, "win-host");
        auto graceFx = winSm.OnRemoteInputBatch(SoftKvm::KvmInputBatch{ 91, SoftKvm::kBatchFlagKeepalive, {} }, 250);
        EXPECT_TRUE(!graceFx.sendControlSync.has_value());

        auto orphanFx = winSm.OnRemoteInputBatch(SoftKvm::KvmInputBatch{ 92, SoftKvm::kBatchFlagKeepalive, {} }, 450);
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
        SoftKvm::KvmControlSyncMessage legacy{ 42, "emergency_reclaim", "", "", 0 };
        std::string legacyJson = SoftKvm::SerializeKvmControlSync(legacy);
        EXPECT_TRUE(legacyJson.find("controllerHostId") == std::string::npos);
        EXPECT_TRUE(legacyJson.find("roleUpdatedAtMs") == std::string::npos);

        // 旧版对端 JSON（无可选字段）解析安全取默认值
        auto old = SoftKvm::ParseKvmControlSync("{\"sessionId\":7,\"action\":\"switch_focus_handoff\",\"targetDisplayKey\":\"d1\"}");
        EXPECT_TRUE(old.has_value());
        EXPECT_TRUE(old->controllerHostId.empty());
        EXPECT_EQ(old->roleUpdatedAtMs, 0);

        SoftKvm::KvmControlSyncMessage sync{ 0, "role_sync", "", "mac-host", 1765757002999LL };
        auto dec = SoftKvm::ParseKvmControlSync(SoftKvm::SerializeKvmControlSync(sync));
        EXPECT_TRUE(dec.has_value() && *dec == sync);

        // role_sync 即使字段为空 / 0 也必须显式写出（对端离线点被控 + 从未选过）
        SoftKvm::KvmControlSyncMessage empty{ 0, "role_sync", "", "", 0 };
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

        // (a) 被控端：触发键 / 切源跟随被忽略，Locked 下贴边也不跨出
        SoftKvm::SoftKvmStateMachine winSm;
        SoftKvm::SoftKvmConfig cfg{};
        cfg.enabled = true;
        cfg.followFocusOnInputSwitch = true;
        cfg.role = SoftKvm::KvmRole::Controlled;
        winSm.Configure(cfg, "win-host");
        winSm.UpdateContext(true, winTopo, macTopo, layout);
        auto trig = winSm.OnLocalTriggerHeldChanged(true, 10);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(!trig.updatePortalVisual.has_value());
        auto edge = winSm.OnLocalCursorAt(0.0, 540.0, -5, 0, 20);
        EXPECT_TRUE(!edge.sendCrossEnter.has_value());
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);
        auto handoff = winSm.OnLocalSwitchedDisplayToPeer(30);
        EXPECT_TRUE(!handoff.sendCrossEnter.has_value());
        auto handoffSync = winSm.OnRemoteControlSync(SoftKvm::KvmControlSyncMessage{ 0, "switch_focus_handoff", "", "", 0 }, 40);
        EXPECT_TRUE(!handoffSync.sendCrossEnter.has_value());
        winSm.OnLocalTriggerHeldChanged(false, 50);

        // (b) 被控端 ControlledByPeer + 对端武装返回边缝：OnLocalCursorAt 必须照常检测并发 CrossLeave
        auto entered = winSm.OnRemoteCrossEnter(SoftKvm::KvmCrossEnterMessage{ 9, "mac-host", "win-disp-1", 1500.0, 540.0, true, 100 }, 100);
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::ControlledByPeer);
        EXPECT_TRUE(entered.warpLocalCursor.has_value());
        winSm.OnRemoteInputBatch(SoftKvm::KvmInputBatch{ 9, SoftKvm::kBatchFlagCrossingArmedOnRemote, {} }, 110);
        EXPECT_TRUE(winSm.CrossingArmedOnRemote());
        winSm.OnLocalCursorAt(40.0, 540.0, -10, 0, 120);
        auto back = winSm.OnLocalCursorAt(0.0, 540.0, -40, 0, 130);
        EXPECT_TRUE(back.sendCrossLeave.has_value());
        EXPECT_EQ(winSm.State(), SoftKvm::KvmState::Locked);

        // (c) 主控端：拒绝 CrossEnter -> emergency_reclaim + role_sync 自愈，不进入 ControlledByPeer；忽略 0x32 注入
        SoftKvm::SoftKvmStateMachine macSm;
        SoftKvm::SoftKvmConfig mcfg{};
        mcfg.enabled = true;
        mcfg.role = SoftKvm::KvmRole::Controller;
        mcfg.controllerHostId = "mac-host";
        mcfg.roleUpdatedAtMs = 4242;
        macSm.Configure(mcfg, "mac-host");
        macSm.UpdateContext(true, macTopo, winTopo, layout);
        auto rejected = macSm.OnRemoteCrossEnter(SoftKvm::KvmCrossEnterMessage{ 77, "win-host", "mac-disp-1", 10.0, 10.0, true, 200 }, 200);
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::Locked);
        EXPECT_TRUE(rejected.sendControlSync.has_value());
        EXPECT_EQ(rejected.sendControlSync->action, "emergency_reclaim");
        EXPECT_EQ(rejected.sendControlSync->sessionId, 77u);
        EXPECT_TRUE(!rejected.warpLocalCursor.has_value());
        EXPECT_TRUE(rejected.sendRoleSync.has_value());
        EXPECT_EQ(rejected.sendRoleSync->action, "role_sync");
        EXPECT_EQ(rejected.sendRoleSync->controllerHostId, "mac-host");
        EXPECT_EQ(rejected.sendRoleSync->roleUpdatedAtMs, 4242);
        auto ignoredBatch = macSm.OnRemoteInputBatch(SoftKvm::KvmInputBatch{ 77, 0, {} }, 600);
        EXPECT_TRUE(!ignoredBatch.sendControlSync.has_value());
        EXPECT_EQ(macSm.State(), SoftKvm::KvmState::Locked);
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
} // namespace

int main()
{
    std::cout << "Running SoftKvmTests...\n";
    RunTest("PeerMessageType 0x30..0x34 byte alignment", TestPeerMessageTypesAligned);
    RunTest("HidKeyMap full bidirectional round-trip & swapCmdCtrl", TestHidKeyMapFullBidirectionalRoundTrip);
    RunTest("KvmInputBatch 8B+12B big-endian & JSON codecs", TestBinaryBatchAndJsonCodecs);
    RunTest("Hold-to-Cross state machine (Landscape Mac <-> Portrait Win)", TestHoldToCrossStateMachineLandscapeMacPortraitWin);
    RunTest("3x Esc, triggers, 2.5ms coalescer, wheel accumulator, 1500ms watchdog, schtasks", TestCoalescerWheelEscWatchdogAndSchtasks);
    RunTest("Multi-screen UnifiedWorkspaceLayout Soft KVM seam resolution", TestMultiScreenUnifiedWorkspaceSeams);
    RunTest("Edge-latch on cross and return (require trigger release)", TestEdgeLatchOnCrossAndReturn);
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

    std::cout << "SoftKvmTests summary: " << g_passed << " passed, " << g_failed << " failed.\n";
    return g_failed == 0 ? 0 : 1;
}
