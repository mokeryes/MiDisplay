#include "DiagnosticReportBuilder.h"
#include "LanScanner.h"
#include "LocalSeamWarp.h"
#include "PeerLayout.h"
#include "PeerProtocol.h"
#include "PortHostSync.h"
#include "ScreenCalibrationOverlay.h"
#include "SystemDisplay.h"
#include "TrayProtocol.h"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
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
        int beforeFail = g_failed;
        fn();
        if (g_failed == beforeFail)
        {
            ++g_passed;
            std::cout << "  ✓ " << name << "\n";
        }
        else
        {
            std::cout << "  ✗ " << name << "\n";
        }
    }

    // 1. "MDP1" (v=2) UDP beacon/discover + "MDH2" probe_hello/probe_ack/client_hello/server_hello + 0x03 Unpair
    void TestV2DiscoveryAndHandshakeCodecs()
    {
        // UDP discover & beacon
        PeerProtocol::PeerBeaconPacket disc{};
        disc.kind = "discover";
        disc.hostId = "win-host-01";
        disc.hostName = "Moker-PC";
        disc.os = "Windows"; // 序列化必须归一化为小写 "windows"
        disc.isLinkLocal = true;
        disc.isWiredHint = true;
        disc.tsMs = 1765756800000;

        auto udpRaw = PeerProtocol::EncodeUdpBeaconPacket(disc);
        EXPECT_TRUE(udpRaw.size() > 4);
        EXPECT_EQ(udpRaw[0], 'M');
        EXPECT_EQ(udpRaw[1], 'D');
        EXPECT_EQ(udpRaw[2], 'P');
        EXPECT_EQ(udpRaw[3], '1');

        auto udpJson = PeerProtocol::DecodeUdpMagicJson(udpRaw.data(), udpRaw.size());
        EXPECT_TRUE(udpJson.has_value());
        auto parsedDisc = PeerProtocol::ParseUdpBeaconPacket(*udpJson);
        EXPECT_TRUE(parsedDisc.has_value());
        EXPECT_EQ(parsedDisc->v, 2);
        EXPECT_EQ(parsedDisc->kind, "discover");
        EXPECT_EQ(parsedDisc->os, "windows");
        EXPECT_EQ(parsedDisc->hostId, "win-host-01");
        EXPECT_TRUE(parsedDisc->isLinkLocal && parsedDisc->isWiredHint);

        // MDH2 probe_hello -> probe_ack
        PeerProtocol::ProbeHelloPacket ph{};
        ph.hostId = "mac-host-02";
        ph.hostName = "MacBook Pro";
        ph.os = "macOS";
        ph.tsMs = 1765756800100;
        auto phFrame = PeerProtocol::EncodeHandshakeFrame(PeerProtocol::SerializeProbeHello(ph));
        EXPECT_TRUE(phFrame.has_value());
        EXPECT_EQ((*phFrame)[0], 'M');
        EXPECT_EQ((*phFrame)[1], 'D');
        EXPECT_EQ((*phFrame)[2], 'H');
        EXPECT_EQ((*phFrame)[3], '2');

        size_t consumed = 0;
        auto phDecoded = PeerProtocol::DecodeHandshakeFrame(phFrame->data(), phFrame->size(), &consumed);
        EXPECT_TRUE(phDecoded.has_value());
        EXPECT_EQ(consumed, phFrame->size());
        auto phParsed = PeerProtocol::ParseProbeHello(*phDecoded);
        EXPECT_TRUE(phParsed.has_value());
        EXPECT_EQ(phParsed->v, 2);
        EXPECT_EQ(phParsed->os, "macos");
        EXPECT_EQ(phParsed->hostName, "MacBook Pro");

        // 破坏魔数 (MDH1) 必须被拒绝
        auto badMagic = *phFrame;
        badMagic[3] = '1';
        EXPECT_TRUE(!PeerProtocol::DecodeHandshakeFrame(badMagic.data(), badMagic.size()).has_value());

        PeerProtocol::ProbeAckPacket pa{};
        pa.ok = true;
        pa.hostId = "win-host-01";
        pa.hostName = "Moker-PC";
        pa.os = "windows";
        pa.tsMs = 1765756800105;
        auto paParsed = PeerProtocol::ParseProbeAck(PeerProtocol::SerializeProbeAck(pa));
        EXPECT_TRUE(paParsed.has_value());
        EXPECT_TRUE(paParsed->ok);
        EXPECT_EQ(paParsed->hostId, "win-host-01");

        // MDH2 client_hello / server_hello (含 error: null 与时间戳回显)
        PeerProtocol::ClientHelloPacket ch{};
        ch.channel = "control";
        ch.hostId = "mac-host-02";
        ch.hostName = "MacBook Pro";
        ch.os = "macos";
        ch.clientTsMs = 1765756800500;
        auto chParsed = PeerProtocol::ParseClientHello(PeerProtocol::SerializeClientHello(ch));
        EXPECT_TRUE(chParsed.has_value());
        EXPECT_EQ(*chParsed, ch);

        PeerProtocol::ServerHelloPacket sh{};
        sh.ok = true;
        sh.hostId = "win-host-01";
        sh.hostName = "Moker-PC";
        sh.os = "windows";
        sh.clientTsEchoMs = 1765756800500;
        sh.serverTsMs = 1765756800512;
        std::string shJson = PeerProtocol::SerializeServerHello(sh);
        EXPECT_TRUE(shJson.find("\"error\":null") != std::string::npos);
        auto shParsed = PeerProtocol::ParseServerHello(shJson);
        EXPECT_TRUE(shParsed.has_value());
        EXPECT_TRUE(shParsed->ok);
        EXPECT_TRUE(shParsed->error.empty());
        EXPECT_EQ(shParsed->clientTsEchoMs, 1765756800500);
        EXPECT_EQ(shParsed->serverTsMs, 1765756800512);

        // 0x03 PeerUnpairNotify
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::PeerUnpairNotify), 0x03u);
        auto upParsed = PeerProtocol::ParsePeerUnpairNotify(
            PeerProtocol::SerializePeerUnpairNotify(PeerProtocol::PeerUnpairNotifyPacket{ "win-host-01" }));
        EXPECT_TRUE(upParsed.has_value());
        EXPECT_EQ(upParsed->hostId, "win-host-01");
    }

    // 2. 握手后 12B 大端明文二进制帧编解码与 TCP 半包/粘包流式解码
    void TestPlaintextBinaryFrameStream()
    {
        std::string const p1 = "{\"tsMs\":1765756900000}";
        std::string const p2 = "hello-synergy-v2";
        auto f1 = PeerProtocol::EncodePlainFrame(
            PeerProtocol::PeerMessageType::HeartbeatPing,
            reinterpret_cast<uint8_t const*>(p1.data()), p1.size(), 0, 1);
        auto f2 = PeerProtocol::EncodePlainFrame(
            PeerProtocol::PeerMessageType::SharedLayoutSync,
            reinterpret_cast<uint8_t const*>(p2.data()), p2.size(), 7, 2);
        auto f3 = PeerProtocol::EncodePlainFrame(
            PeerProtocol::PeerMessageType::PeerUnpairNotify,
            nullptr, 0, 0, 3);
        EXPECT_TRUE(f1 && f2 && f3);
        // 严格无 16B GCM Tag：总长度 = 12 + payloadLen
        EXPECT_EQ(f1->size(), 12u + p1.size());
        EXPECT_EQ(f2->size(), 12u + p2.size());
        EXPECT_EQ(f3->size(), 12u);

        // 拼接成连续字节流，按奇特块大小分片喂入 PlainFrameStreamDecoder
        std::vector<uint8_t> stream;
        stream.insert(stream.end(), f1->begin(), f1->end());
        stream.insert(stream.end(), f2->begin(), f2->end());
        stream.insert(stream.end(), f3->begin(), f3->end());

        PeerProtocol::PlainFrameStreamDecoder decoder;
        std::vector<PeerProtocol::PlainFrame> frames;
        size_t pos = 0;
        size_t const chunkSizes[] = { 5, 7, 3, 19, 1, 100 };
        size_t cIdx = 0;
        while (pos < stream.size())
        {
            size_t step = std::min(chunkSizes[cIdx % 6], stream.size() - pos);
            EXPECT_TRUE(decoder.Feed(stream.data() + pos, step, frames));
            pos += step;
            ++cIdx;
        }
        EXPECT_EQ(decoder.BufferedBytes(), 0u);
        EXPECT_EQ(frames.size(), 3u);
        EXPECT_EQ(frames[0].header.msgType, PeerProtocol::PeerMessageType::HeartbeatPing);
        EXPECT_EQ(frames[0].header.seqLow32, 1u);
        EXPECT_EQ(std::string(frames[0].payload.begin(), frames[0].payload.end()), p1);
        EXPECT_EQ(frames[1].header.msgType, PeerProtocol::PeerMessageType::SharedLayoutSync);
        EXPECT_EQ(frames[1].header.streamId, 7u);
        EXPECT_EQ(frames[1].header.seqLow32, 2u);
        EXPECT_EQ(std::string(frames[1].payload.begin(), frames[1].payload.end()), p2);
        EXPECT_EQ(frames[2].header.msgType, PeerProtocol::PeerMessageType::PeerUnpairNotify);
        EXPECT_TRUE(frames[2].payload.empty());

        // 超限 payloadLen (> 1MiB) 必须拒绝
        std::array<uint8_t, 12> badHdr{};
        PeerProtocol::WriteBe32(badHdr.data(), PeerProtocol::kMaxFramePayloadBytes + 1u);
        EXPECT_TRUE(!decoder.Feed(badHdr.data(), badHdr.size(), frames));
    }

    // 3. 网络时钟校准 (CanonicalClock) + UnifiedWorkspaceLayout 严格最新时间戳 LWW
    void TestClockCalibrationAndUnifiedLayoutLww()
    {
        // 假设对端时钟比本机快 5000 ms，网络单程延迟 10 ms (RTT = 20 ms)
        // t1 = 100000, t2 = 105010, t3 = 100020 -> offset = 105010 - 100010 = +5000 ms
        int64_t off = PeerLayout::EstimatePeerMinusLocalOffsetMs(100000, 105010, 100020);
        EXPECT_EQ(off, 5000);

        PeerLayout::CanonicalClock clk;
        clk.RecordSample(100000, 105010, 100020);
        // localHostId ("aaa") < peerHostId ("zzz") -> 本机就是参考时钟，bias = 0
        EXPECT_EQ(clk.ClockBiasMs("aaa", "zzz", true), 0);
        // localHostId ("zzz") > peerHostId ("aaa") -> 对齐到较小 hostId 的时钟，bias = +5000
        EXPECT_EQ(clk.ClockBiasMs("zzz", "aaa", true), 5000);
        // 离线后保留上次校准偏移
        EXPECT_EQ(clk.ClockBiasMs("zzz", "aaa", false), 5000);

        // 单调递增保护：即使系统时钟回拨，CanonicalNowMs 仍严格 >= currentLayoutUpdatedAtMs + 1
        int64_t ts = clk.CanonicalNowMs(100000, "zzz", "aaa", true, 200000);
        EXPECT_EQ(ts, 200001);

        // UnifiedWorkspaceLayout JSON 往返与严格最新 updatedAtMs 获胜
        PeerProtocol::UnifiedWorkspaceLayout localL{};
        localL.v = 2;
        localL.updatedAtMs = 1765757000100;
        localL.updatedByHostId = "host-a";
        localL.applyToSystem = false;
        PeerProtocol::UnifiedDisplayPlacement d1{};
        d1.hostId = "host-a";
        d1.hostOs = "windows";
        d1.hostName = "Moker-PC";
        d1.displayKey = "win-builtin";
        d1.name = "Built-in";
        d1.isBuiltin = true;
        d1.isPrimary = true;
        d1.widthMm = 344.0;
        d1.heightMm = 215.0;
        d1.logicalW = 2560.0;
        d1.logicalH = 1600.0;
        d1.xMm = 0.0;
        d1.yMm = 0.0;
        localL.displays.push_back(d1);

        auto parsed = PeerProtocol::ParseUnifiedWorkspaceLayout(PeerProtocol::SerializeUnifiedWorkspaceLayout(localL));
        EXPECT_TRUE(parsed.has_value());
        EXPECT_EQ(*parsed, localL);

        auto remoteNewer = localL;
        remoteNewer.updatedAtMs = 1765757000200;
        remoteNewer.updatedByHostId = "host-b";
        remoteNewer.applyToSystem = true;
        EXPECT_TRUE(PeerLayout::IsRemoteUnifiedLayoutNewer(localL, remoteNewer));
        EXPECT_EQ(PeerLayout::ResolveUnifiedLayoutConflict(localL, remoteNewer).updatedAtMs, 1765757000200);

        auto remoteOlder = localL;
        remoteOlder.updatedAtMs = 1765757000050;
        remoteOlder.updatedByHostId = "host-z";
        EXPECT_TRUE(!PeerLayout::IsRemoteUnifiedLayoutNewer(localL, remoteOlder));
        EXPECT_EQ(PeerLayout::ResolveUnifiedLayoutConflict(localL, remoteOlder).updatedAtMs, 1765757000100);

        // 同时间戳按 updatedByHostId 字典序决胜
        auto remoteTieWin = localL;
        remoteTieWin.updatedByHostId = "host-z";
        EXPECT_TRUE(PeerLayout::IsRemoteUnifiedLayoutNewer(localL, remoteTieWin));
    }

    // 4. Per-OS Filtered System Projection: 忽略 Mac 屏 & 闭合跨系统夹心缝隙
    //    [Win Builtin] [Mac Landscape] [Win Portrait] -> [Win Builtin] [Win Portrait]
    void TestProjectHostDisplaysToOsOriginsClosesSandwichGap()
    {
        PeerProtocol::UnifiedWorkspaceLayout layout{};
        layout.v = 2;
        layout.updatedAtMs = 1765757000500;
        layout.updatedByHostId = "win-host";
        layout.applyToSystem = true;

        // Win Builtin (Primary): 300x200mm at x=0, y=0 (1920x1080 px)
        PeerProtocol::UnifiedDisplayPlacement winBuiltin{};
        winBuiltin.hostId = "win-host";
        winBuiltin.hostOs = "windows";
        winBuiltin.displayKey = "win-builtin";
        winBuiltin.isBuiltin = true;
        winBuiltin.isPrimary = true;
        winBuiltin.widthMm = 300.0;
        winBuiltin.heightMm = 200.0;
        winBuiltin.logicalW = 1920.0;
        winBuiltin.logicalH = 1080.0;
        winBuiltin.xMm = 0.0;
        winBuiltin.yMm = 0.0;

        // Mac Landscape 夹在中间: 600x336mm at x=300, y=-68
        PeerProtocol::UnifiedDisplayPlacement macMid{};
        macMid.hostId = "mac-host";
        macMid.hostOs = "macos";
        macMid.displayKey = "mac-ext";
        macMid.isBuiltin = false;
        macMid.isPrimary = true;
        macMid.widthMm = 600.0;
        macMid.heightMm = 336.0;
        macMid.logicalW = 2560.0;
        macMid.logicalH = 1440.0;
        macMid.xMm = 300.0;
        macMid.yMm = -68.0;

        // Win Portrait 在最右侧: 336x600mm at x=900, y=-100 (1440x2560 px)
        PeerProtocol::UnifiedDisplayPlacement winPortrait{};
        winPortrait.hostId = "win-host";
        winPortrait.hostOs = "windows";
        winPortrait.displayKey = "win-portrait";
        winPortrait.pnpId = "XMI27B3";
        winPortrait.serialNumber = 87654321;
        winPortrait.isBuiltin = false;
        winPortrait.isPrimary = false;
        winPortrait.rotationDegrees = 90;
        winPortrait.widthMm = 336.0;
        winPortrait.heightMm = 600.0;
        winPortrait.logicalW = 1440.0;
        winPortrait.logicalH = 2560.0;
        winPortrait.xMm = 900.0;
        winPortrait.yMm = -100.0;

        layout.displays = { winBuiltin, macMid, winPortrait };

        std::vector<PeerLayout::OsDisplayTarget> winActive = {
            { "win-builtin", "LEN0001", 0, 1920, 1080, true },
            { "win-portrait", "XMI27B3", 87654321, 1440, 2560, false },
        };

        auto projected = PeerLayout::ProjectHostDisplaysToOsOrigins(layout, "win-host", winActive);
        EXPECT_EQ(projected.size(), 2u);
        // Primary stays at (0, 0)
        EXPECT_EQ(projected[0].displayKey, "win-builtin");
        EXPECT_EQ(projected[0].osX, 0);
        EXPECT_EQ(projected[0].osY, 0);
        // Win Portrait 紧贴 Win Builtin 右缘 (osX == 1920)，彻底消除中间 600mm Mac 屏缝隙！
        // 跨 PPI 重叠中点投影: ov=[0,200], yRefMm=100 -> yRefOs=540 -> rawY = round(540 - (200/600)*2560) = -313
        EXPECT_EQ(projected[1].displayKey, "win-portrait");
        EXPECT_EQ(projected[1].osX, 1920);
        EXPECT_EQ(projected[1].osY, -313);

        // 若单屏 Mac 执行投影，仅返回 1 项 (0, 0) 无操作
        auto macProjected = PeerLayout::ProjectHostDisplaysToOsOrigins(
            layout, "mac-host", { { "mac-ext", "DELA1B2", 12345, 2560, 1440, true } });
        EXPECT_EQ(macProjected.size(), 1u);
        EXPECT_EQ(macProjected[0].osX, 0);
        EXPECT_EQ(macProjected[0].osY, 0);
    }

    // 5. OS-to-mm BFS + 共享双输入显示器活跃去重 + 重叠推离
    void TestOsBfsAndSharedMonitorOccupancyDedup()
    {
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host";
        winTopo.hostName = "Moker-PC";
        winTopo.os = "windows";
        winTopo.activeDisplayCount = 2;

        PeerProtocol::PeerDisplayDescriptor w1{};
        w1.displayKey = "win-builtin";
        w1.isActive = true; w1.isBuiltin = true; w1.isPrimary = true;
        w1.boundsX = 0; w1.boundsY = 0; w1.boundsW = 1920; w1.boundsH = 1080;
        w1.orientedWidthMm = 344.0; w1.orientedHeightMm = 194.0;

        PeerProtocol::PeerDisplayDescriptor w2{};
        w2.displayKey = "win-shared-27u";
        w2.pnpId = "XMI27B3"; w2.serialNumber = 99887766;
        w2.isActive = true; w2.isBuiltin = false; w2.isPrimary = false;
        w2.boundsX = 1920; w2.boundsY = -540; w2.boundsW = 2560; w2.boundsH = 1440;
        w2.orientedWidthMm = 597.0; w2.orientedHeightMm = 336.0;
        winTopo.displays = { w1, w2 };

        auto mmPlacements = PeerLayout::ConvertHostTopologyToMmPlacements(winTopo, 10.0, 20.0);
        EXPECT_EQ(mmPlacements.size(), 2u);
        EXPECT_NEAR(mmPlacements[0].xMm, 10.0, 0.01);
        EXPECT_NEAR(mmPlacements[0].yMm, 20.0, 0.01);
        EXPECT_NEAR(mmPlacements[1].xMm, 10.0 + 344.0, 0.01);
        // 跨 PPI OS 垂直重叠中点反推: ovOs=[0,900], yRefOs=450 -> yRefMm=20+(450/1080)*194=100.833 -> yMm=100.833-(990/1440)*336=-130.2
        EXPECT_NEAR(mmPlacements[1].yMm, -130.2, 0.1);

        // 对端 Mac 报告 Built-in 活跃 + 同一台共享外接屏 XMI27B3 (99887766) 非活跃（已切给 Win）
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host";
        macTopo.hostName = "MacBook Pro";
        macTopo.os = "macos";
        macTopo.activeDisplayCount = 1;

        PeerProtocol::PeerDisplayDescriptor m1{};
        m1.displayKey = "mac-builtin";
        m1.isActive = true; m1.isBuiltin = true; m1.isPrimary = true;
        m1.boundsX = 0; m1.boundsY = 0; m1.boundsW = 1512; m1.boundsH = 982;
        m1.orientedWidthMm = 302.0; m1.orientedHeightMm = 196.0;

        PeerProtocol::PeerDisplayDescriptor m2{};
        m2.displayKey = "mac-shared-27u";
        m2.pnpId = "XMI27B3"; m2.serialNumber = 99887766;
        m2.isActive = false; // 离线，不应出现在 UnifiedWorkspaceLayout 中
        macTopo.displays = { m1, m2 };

        auto merged = PeerLayout::SynthesizeOrMergeUnifiedLayout(std::nullopt, winTopo, macTopo, 1765757001000, false);
        EXPECT_EQ(merged.displays.size(), 3u); // win-builtin, win-shared-27u, mac-builtin
        // Mac 集群自动紧贴 Windows 最右缘 (344 + 597 = 941mm)
        EXPECT_EQ(merged.displays[2].hostId, "mac-host");
        EXPECT_NEAR(merged.displays[2].xMm, 344.0 + 597.0, 0.01);
    }

    // 6. Link-Local / RFC 1918 网卡过滤、RTT 滞回选路、EDID 解析、跨主机 DDC 与 v1/v2 配置向后兼容
    void TestLegacyCompatibilityAndNetworkUtilities()
    {
        auto llValid = LanScanner::ParseIPv4("169.254.42.10");
        auto pubIp = LanScanner::ParseIPv4("8.8.8.8");
        EXPECT_TRUE(llValid && pubIp);
        EXPECT_TRUE(LanScanner::IsLinkLocalIPv4(*llValid));
        EXPECT_TRUE(LanScanner::IsPeerEligibleIPv4(*llValid));
        EXPECT_TRUE(!LanScanner::IsPeerEligibleIPv4(*pubIp));

        PeerLayout::EndpointSelector sel;
        sel.UpsertBeacon("192.168.1.80", 49528, 49529, false, false, 1000);
        sel.RecordRttSample("192.168.1.80", 2000.0, 1050);
        bool switched = false;
        auto best = sel.SelectBest(1100, &switched);
        EXPECT_TRUE(best.has_value() && switched);
        EXPECT_EQ(best->ip, "192.168.1.80");

        sel.UpsertBeacon("169.254.99.2", 49528, 49529, true, true, 1500);
        sel.RecordRttSample("169.254.99.2", 350.0, 1550);
        best = sel.SelectBest(1600, &switched);
        EXPECT_TRUE(best.has_value() && !switched);
        sel.RecordRttSample("169.254.99.2", 350.0, 1700);
        best = sel.SelectBest(1750, &switched);
        EXPECT_TRUE(best.has_value() && switched);
        EXPECT_EQ(best->ip, "169.254.99.2");

        // 旧版 v1 PeerLinkConfig JSON（无 unifiedLayout、无 pairedAtMs，有 peerIdPubHex）必须无损解析
        std::string const legacyV1Json =
            R"({"localHostId":"550e8400-e29b-41d4-a716-446655440000",)"
            R"("localIdPubHex":"04abcd","localIdPrivHex":"1234",)"
            R"("trustedPeer":{"peerHostId":"660e8400-e29b-41d4-a716-446655440001","peerHostName":"Old-Mac","peerOs":"macOS","peerIdPubHex":"04ef01"},)"
            R"("sharedLayout":{"revision":2,"updatedByHostId":"550e8400-e29b-41d4-a716-446655440000","updatedAtMs":1000,"adjacency":{"edgeOnAnchor":"left","offsetMm":-12.5}}})";
        auto parsedLegacy = PeerProtocol::ParsePeerLinkConfig(legacyV1Json);
        EXPECT_TRUE(parsedLegacy.has_value());
        EXPECT_TRUE(parsedLegacy->HasLocalIdentity());
        EXPECT_TRUE(parsedLegacy->IsPaired());
        EXPECT_EQ(parsedLegacy->trustedPeer->peerHostName, "Old-Mac");
        EXPECT_EQ(parsedLegacy->trustedPeer->peerOs, "macos");
        EXPECT_EQ(parsedLegacy->sharedLayout.revision, 2);

        // 新版 v2 PeerLinkConfig JSON（无任何密钥，含 unifiedLayout）往返一致
        PeerProtocol::PeerLinkConfig v2Cfg{};
        v2Cfg.localHostId = "win-uuid-v2";
        v2Cfg.trustedPeer = PeerProtocol::TrustedPeerRecord{ "mac-uuid-v2", "MacBook Pro", "macos", 1765757000000, "" };
        v2Cfg.unifiedLayout.updatedAtMs = 1765757000999;
        v2Cfg.unifiedLayout.updatedByHostId = "win-uuid-v2";
        auto v2Parsed = PeerProtocol::ParsePeerLinkConfig(PeerProtocol::SerializePeerLinkConfig(v2Cfg));
        EXPECT_TRUE(v2Parsed.has_value());
        EXPECT_TRUE(v2Parsed->IsPaired());
        EXPECT_EQ(v2Parsed->trustedPeer->peerHostId, "mac-uuid-v2");
        EXPECT_EQ(v2Parsed->trustedPeer->pairedAtMs, 1765757000000);
        EXPECT_EQ(v2Parsed->unifiedLayout.updatedAtMs, 1765757000999);
    }

    void TestMouseSpeedNegotiation()
    {
        using namespace PeerProtocol;
        auto legacy = ParsePeerHostTopology(R"({"hostId":"old"})");
        EXPECT_TRUE(legacy && !legacy->rawUnscaledMouseDeltaSupported);
        EXPECT_TRUE(!legacy->crossMouseSpeed && !legacy->systemMouseSpeedScale);
        EXPECT_TRUE(!WindowsMouseSpeedScale(0) && !WindowsMouseSpeedScale(21));
        EXPECT_EQ(WindowsMouseSpeedScale(8), 0.75);
        EXPECT_EQ(WindowsMouseSpeedScale(10), 1.0);
        EXPECT_EQ(MouseSpeedMarker(0.6875), 69u);
        EXPECT_EQ(MouseSpeedMarker(WindowsMouseSpeedScale(1)), 25u);
        EXPECT_EQ(MouseSpeedMarker(WindowsMouseSpeedScale(20)), 200u);
        EXPECT_TRUE(!MouseSpeedMarker(std::nullopt));

        PeerHostTopology topo{};
        topo.hostId = "win";
        topo.rawUnscaledMouseDeltaSupported = true;
        topo.systemMouseSpeedScale = 0.6875;
        topo.crossMouseSpeed = CrossMouseSpeed{};
        EXPECT_TRUE(SerializePeerHostTopology(topo).find("crossMouseSpeedScale") == std::string::npos);
        for (uint32_t percent = 25; percent <= 200; ++percent)
        {
            topo.crossMouseSpeed = CrossMouseSpeed{ percent, 1844674407370LL, "win" };
            auto copy = ParsePeerHostTopology(SerializePeerHostTopology(topo));
            EXPECT_TRUE(copy && copy->rawUnscaledMouseDeltaSupported && copy->systemMouseSpeedScale == 0.6875);
            EXPECT_EQ(copy->crossMouseSpeed, topo.crossMouseSpeed);
        }
        auto bad = ParsePeerHostTopology(
            R"({"hostId":"old","rawUnscaledMouseDeltaSupported":1,"systemMouseSpeedScale":-1,"crossMouseSpeedScale":2.01,"crossMouseSpeedUpdatedAtMs":123,"crossMouseSpeedUpdatedBy":"old"})");
        EXPECT_TRUE(bad && !bad->rawUnscaledMouseDeltaSupported && !bad->systemMouseSpeedScale && !bad->crossMouseSpeed);
        CrossMouseSpeed local{ 100, 11, "mac" }, newer{ 120, 12, "win" }, tie{ 60, 11, "win" };
        EXPECT_TRUE(newer.ShouldReplace(local, "mac", "win"));
        EXPECT_TRUE(!local.ShouldReplace(newer, "mac", "win"));
        EXPECT_TRUE(!newer.ShouldReplace(newer, "mac", "win"));
        EXPECT_TRUE(tie.ShouldReplace(local, "win", "mac") && !local.ShouldReplace(tie, "mac", "win"));
        EXPECT_TRUE(!newer.ShouldReplace(local, "mac", "unrelated"));
        EXPECT_TRUE(!CrossMouseSpeed{}.ShouldReplace(local, "win", "mac"));
    }

    // 7. PeerHostTopology 新增 localTransport / localLinkLocal 往返与旧版 JSON 向后兼容
    void TestHostTopologyTransportFieldsCompat()
    {
        PeerProtocol::PeerHostTopology topo{};
        topo.hostId = "win-host";
        topo.hostName = "Moker-PC";
        topo.os = "windows";
        topo.localTransport = "wired";
        topo.localLinkLocal = true;
        auto json = PeerProtocol::SerializePeerHostTopology(topo);
        EXPECT_TRUE(json.find("\"localTransport\":\"wired\"") != std::string::npos);
        EXPECT_TRUE(json.find("\"localLinkLocal\":true") != std::string::npos);
        auto parsed = PeerProtocol::ParsePeerHostTopology(json);
        EXPECT_TRUE(parsed.has_value());
        EXPECT_EQ(parsed->localTransport, "wired");
        EXPECT_TRUE(parsed->localLinkLocal);
        EXPECT_TRUE(*parsed == topo);

        topo.localTransport = "WiFi";
        topo.localLinkLocal = false;
        auto parsedWifi = PeerProtocol::ParsePeerHostTopology(PeerProtocol::SerializePeerHostTopology(topo));
        EXPECT_TRUE(parsedWifi.has_value());
        EXPECT_EQ(parsedWifi->localTransport, "wifi");
        EXPECT_TRUE(!parsedWifi->localLinkLocal);

        // 旧版（无新字段）JSON：缺省为空串 / false
        auto legacy = PeerProtocol::ParsePeerHostTopology(
            R"({"hostId":"mac-host","hostName":"MacBook","os":"macos","activeDisplayCount":0,"displays":[]})");
        EXPECT_TRUE(legacy.has_value());
        EXPECT_TRUE(legacy->localTransport.empty());
        EXPECT_TRUE(!legacy->localLinkLocal);

        // 未知取值归一化为 unknown
        auto weird = PeerProtocol::ParsePeerHostTopology(
            R"({"hostId":"x","localTransport":"carrier-pigeon","localLinkLocal":true})");
        EXPECT_TRUE(weird.has_value());
        EXPECT_EQ(weird->localTransport, "unknown");
        EXPECT_TRUE(weird->localLinkLocal);
    }

    // 8. 远端 SharedLayoutSync 4 屏布局 + 本机仅 1 块活跃屏（软断开「仅在 2 上显示」）→ 保留活跃屏坐标并剔除幽灵屏
    void TestRemoteLayoutPrunesGhostDisplays()
    {
        auto makePlacement = [](std::string host, std::string os, std::string key, std::string pnp, uint32_t serial,
                                double x, double y) {
            PeerProtocol::UnifiedDisplayPlacement d{};
            d.hostId = std::move(host);
            d.hostOs = std::move(os);
            d.displayKey = std::move(key);
            d.pnpId = std::move(pnp);
            d.serialNumber = serial;
            d.xMm = x;
            d.yMm = y;
            return d;
        };

        PeerProtocol::UnifiedWorkspaceLayout remote{};
        remote.v = PeerProtocol::kProtocolVersion;
        remote.updatedAtMs = 1765757005000;
        remote.updatedByHostId = "mac-host";
        // 幽灵：Windows 1 号横屏 XMI27B3 serial 0（已软断开）与 3 号屏（已拔出）
        remote.displays.push_back(makePlacement("win-host", "windows", "win-1", "XMI27B3", 0, -700.0, 0.0));
        remote.displays.push_back(makePlacement("win-host", "windows", "win-2", "DEL4321", 777, 0.0, 120.0));
        remote.displays.push_back(makePlacement("win-host", "windows", "win-3", "AOC0001", 5, -700.0, 400.0));
        remote.displays.push_back(makePlacement("mac-host", "macos", "mac-builtin", "", 0, 597.0, 30.0));

        PeerProtocol::PeerHostTopology localTopo{};
        localTopo.hostId = "win-host";
        localTopo.hostName = "Moker-PC";
        localTopo.os = "windows";
        localTopo.activeDisplayCount = 1;
        PeerProtocol::PeerDisplayDescriptor w1{};
        w1.displayKey = "win-1"; w1.pnpId = "XMI27B3"; w1.serialNumber = 0; w1.isActive = false;
        PeerProtocol::PeerDisplayDescriptor w2{};
        w2.displayKey = "win-2"; w2.pnpId = "DEL4321"; w2.serialNumber = 777;
        w2.isActive = true; w2.isPrimary = true;
        w2.boundsX = 0; w2.boundsY = 0; w2.boundsW = 2560; w2.boundsH = 1440;
        w2.orientedWidthMm = 597.0; w2.orientedHeightMm = 336.0;
        localTopo.displays = { w1, w2 };

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host";
        macTopo.hostName = "MacBook Pro";
        macTopo.os = "macos";
        macTopo.activeDisplayCount = 1;
        PeerProtocol::PeerDisplayDescriptor m1{};
        m1.displayKey = "mac-builtin"; m1.isActive = true; m1.isBuiltin = true; m1.isPrimary = true;
        m1.boundsX = 0; m1.boundsY = 0; m1.boundsW = 1512; m1.boundsH = 982;
        m1.orientedWidthMm = 302.0; m1.orientedHeightMm = 196.0;
        macTopo.displays = { m1 };

        auto merged = PeerLayout::SynthesizeOrMergeUnifiedLayout(remote, localTopo, macTopo, remote.updatedAtMs, false);
        EXPECT_EQ(merged.displays.size(), 2u);
        bool sawWin2 = false;
        bool sawMac = false;
        for (auto const& d : merged.displays)
        {
            EXPECT_TRUE(d.displayKey != "win-1");
            EXPECT_TRUE(d.displayKey != "win-3");
            EXPECT_TRUE(!(d.pnpId == "XMI27B3" && d.serialNumber == 0));
            if (d.displayKey == "win-2")
            {
                sawWin2 = true;
                EXPECT_NEAR(d.xMm, 0.0, 0.01);
                EXPECT_NEAR(d.yMm, 120.0, 0.01);
            }
            if (d.displayKey == "mac-builtin")
            {
                sawMac = true;
                EXPECT_NEAR(d.xMm, 597.0, 0.01);
                EXPECT_NEAR(d.yMm, 30.0, 0.01);
            }
        }
        EXPECT_TRUE(sawWin2 && sawMac);
        EXPECT_EQ(merged.updatedAtMs, remote.updatedAtMs);
    }

    // 9. EndpointSelector：非 beacon 回调不得抹掉已由 beacon 确认的 isWiredHint / isLinkLocal
    void TestEndpointSelectorKeepsWiredHint()
    {
        PeerLayout::EndpointSelector sel;
        sel.UpsertBeacon("10.10.10.1", 49528, 49529, false, true, 1000, true);
        auto eps = sel.AllEndpoints();
        EXPECT_EQ(eps.size(), 1u);
        EXPECT_TRUE(eps[0].isWiredHint);

        // TCP 扫描 / 握手回调（fromBeacon=false，hint=false）不应抹回
        sel.UpsertBeacon("10.10.10.1", 49528, 49529, false, false, 1200, false);
        eps = sel.AllEndpoints();
        EXPECT_TRUE(eps[0].isWiredHint);
        EXPECT_EQ(eps[0].lastSeenMs, 1200u);

        // 真实 beacon 明确声明非有线时，允许降级（例如对端切到 Wi-Fi）
        sel.UpsertBeacon("10.10.10.1", 49528, 49529, false, false, 1400, true);
        eps = sel.AllEndpoints();
        EXPECT_TRUE(!eps[0].isWiredHint);

        // 非 beacon 首次发现的新端点保持传入值
        sel.UpsertBeacon("192.168.1.9", 49528, 49529, false, false, 1500, false);
        for (auto const& ep : sel.AllEndpoints())
        {
            if (ep.ip == "192.168.1.9") EXPECT_TRUE(!ep.isWiredHint);
        }
    }

    // 10. 本地主屏离线再回归（refreshLocalPositionsFromOs = true 与 false 两种模式）
    //     3 屏拓扑（对端屏 + 本地副屏 + 本地主屏）→ 本地主屏移除、副屏升主屏 → 本地主屏回归，
    //     所有 3 块屏幕均须精准回到原始坐标，且对端屏不被误推。
    void TestLocalPrimaryDisconnectReconnectPreservesLayout()
    {
        auto findDisp = [](PeerProtocol::UnifiedWorkspaceLayout const& layout,
                           std::string const& hostId,
                           std::string const& key) -> PeerProtocol::UnifiedDisplayPlacement const* {
            for (auto const& d : layout.displays)
            {
                if (d.hostId == hostId && d.displayKey == key) return &d;
            }
            return nullptr;
        };

        auto makeInitialLayout = []() {
            PeerProtocol::UnifiedWorkspaceLayout layout{};
            layout.v = PeerProtocol::kProtocolVersion;
            layout.updatedAtMs = 1765757010000;
            layout.updatedByHostId = "win-host";

            PeerProtocol::UnifiedDisplayPlacement macExt{};
            macExt.hostId = "mac-host";
            macExt.hostOs = "macos";
            macExt.displayKey = "mac-ext";
            macExt.isPrimary = true;
            macExt.widthMm = 336.0;
            macExt.heightMm = 597.0;
            macExt.logicalW = 1440.0;
            macExt.logicalH = 2560.0;
            macExt.xMm = 0.0;
            macExt.yMm = 0.0;

            PeerProtocol::UnifiedDisplayPlacement winSec{};
            winSec.hostId = "win-host";
            winSec.hostOs = "windows";
            winSec.displayKey = "win-secondary";
            winSec.isPrimary = false;
            winSec.widthMm = 597.0;
            winSec.heightMm = 336.0;
            winSec.logicalW = 2560.0;
            winSec.logicalH = 1440.0;
            winSec.xMm = 336.0;
            winSec.yMm = 50.0;

            PeerProtocol::UnifiedDisplayPlacement winPri{};
            winPri.hostId = "win-host";
            winPri.hostOs = "windows";
            winPri.displayKey = "win-primary";
            winPri.isBuiltin = true;
            winPri.isPrimary = true;
            winPri.widthMm = 344.0;
            winPri.heightMm = 216.0;
            winPri.logicalW = 1920.0;
            winPri.logicalH = 1080.0;
            winPri.xMm = 933.0;
            winPri.yMm = 194.0;

            layout.displays = { macExt, winSec, winPri };
            return layout;
        };

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host";
        macTopo.hostName = "MacBook Pro";
        macTopo.os = "macos";
        macTopo.activeDisplayCount = 1;
        {
            PeerProtocol::PeerDisplayDescriptor m{};
            m.displayKey = "mac-ext";
            m.isActive = true;
            m.isPrimary = true;
            m.boundsX = 0; m.boundsY = 0; m.boundsW = 1440; m.boundsH = 2560;
            m.orientedWidthMm = 336.0; m.orientedHeightMm = 597.0;
            macTopo.displays = { m };
        }

        // 阶段 A：本地主屏离线，副屏升为主屏
        PeerProtocol::PeerHostTopology winDisconnected{};
        winDisconnected.hostId = "win-host";
        winDisconnected.hostName = "Moker-PC";
        winDisconnected.os = "windows";
        winDisconnected.activeDisplayCount = 1;
        {
            PeerProtocol::PeerDisplayDescriptor ws{};
            ws.displayKey = "win-secondary";
            ws.isActive = true;
            ws.isPrimary = true;
            ws.boundsX = 0; ws.boundsY = 0; ws.boundsW = 2560; ws.boundsH = 1440;
            ws.orientedWidthMm = 597.0; ws.orientedHeightMm = 336.0;
            winDisconnected.displays = { ws };
        }

        // 阶段 B：本地主屏回归（副屏在主屏左侧，相对偏移 (-597.0, -144.0) mm）
        PeerProtocol::PeerHostTopology winReconnected{};
        winReconnected.hostId = "win-host";
        winReconnected.hostName = "Moker-PC";
        winReconnected.os = "windows";
        winReconnected.activeDisplayCount = 2;
        {
            PeerProtocol::PeerDisplayDescriptor wp{};
            wp.displayKey = "win-primary";
            wp.isActive = true;
            wp.isBuiltin = true;
            wp.isPrimary = true;
            wp.boundsX = 0; wp.boundsY = 0; wp.boundsW = 1920; wp.boundsH = 1080;
            wp.orientedWidthMm = 344.0; wp.orientedHeightMm = 216.0;

            PeerProtocol::PeerDisplayDescriptor ws{};
            ws.displayKey = "win-secondary";
            ws.isActive = true;
            ws.isPrimary = false;
            ws.boundsX = -2560; ws.boundsY = -720; ws.boundsW = 2560; ws.boundsH = 1440;
            ws.orientedWidthMm = 597.0; ws.orientedHeightMm = 336.0;

            winReconnected.displays = { wp, ws };
        }

        for (bool refreshLocal : { true, false })
        {
            auto initial = makeInitialLayout();

            auto afterDisconnect = PeerLayout::SynthesizeOrMergeUnifiedLayout(
                initial, winDisconnected, macTopo, initial.updatedAtMs + 100, refreshLocal);
            EXPECT_EQ(afterDisconnect.displays.size(), 2u);
            auto const* macAfterDisc = findDisp(afterDisconnect, "mac-host", "mac-ext");
            auto const* secAfterDisc = findDisp(afterDisconnect, "win-host", "win-secondary");
            EXPECT_TRUE(macAfterDisc != nullptr && secAfterDisc != nullptr);
            EXPECT_NEAR(macAfterDisc->xMm, 0.0, 0.1);
            EXPECT_NEAR(macAfterDisc->yMm, 0.0, 0.1);
            EXPECT_NEAR(secAfterDisc->xMm, 336.0, 0.1);
            EXPECT_NEAR(secAfterDisc->yMm, 50.0, 0.1);

            auto afterReconnect = PeerLayout::SynthesizeOrMergeUnifiedLayout(
                afterDisconnect, winReconnected, macTopo, initial.updatedAtMs + 200, refreshLocal);
            EXPECT_EQ(afterReconnect.displays.size(), 3u);
            auto const* macAfterRe = findDisp(afterReconnect, "mac-host", "mac-ext");
            auto const* secAfterRe = findDisp(afterReconnect, "win-host", "win-secondary");
            auto const* priAfterRe = findDisp(afterReconnect, "win-host", "win-primary");
            EXPECT_TRUE(macAfterRe != nullptr && secAfterRe != nullptr && priAfterRe != nullptr);
            EXPECT_NEAR(macAfterRe->xMm, 0.0, 0.1);
            EXPECT_NEAR(macAfterRe->yMm, 0.0, 0.1);
            EXPECT_NEAR(secAfterRe->xMm, 336.0, 0.1);
            EXPECT_NEAR(secAfterRe->yMm, 50.0, 0.1);
            EXPECT_NEAR(priAfterRe->xMm, 933.0, 0.1);
            // 跨 PPI OS 重叠中点反推: ws.boundsY=-720 -> ovOs=[0,720], yRefOs=360 -> ws 相对 wp yMm=-180.0 -> wp=50+180=230.0
            EXPECT_NEAR(priAfterRe->yMm, 230.0, 0.2);
        }
    }

    // 11. 对端盒盖再开盖（Mac 发来 TopologyHello 时 Windows 端 SynthesizeOrMergeUnifiedLayout）
    //     验证回归主屏精确落回 (1535.4, 139.6)，且回归对端屏在存活对端屏左侧时亦准确落回左侧。
    void TestPeerClamshellReopenPreservesRelativeOffset()
    {
        auto findDisp = [](PeerProtocol::UnifiedWorkspaceLayout const& layout,
                           std::string const& hostId,
                           std::string const& key) -> PeerProtocol::UnifiedDisplayPlacement const* {
            for (auto const& d : layout.displays)
            {
                if (d.hostId == hostId && d.displayKey == key) return &d;
            }
            return nullptr;
        };

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-host";
        winTopo.hostName = "Moker-PC";
        winTopo.os = "windows";
        winTopo.activeDisplayCount = 1;
        {
            PeerProtocol::PeerDisplayDescriptor wp{};
            wp.displayKey = "win-portrait";
            wp.isActive = true;
            wp.isPrimary = true;
            wp.rotationDegrees = 90;
            wp.boundsX = 0; wp.boundsY = 0; wp.boundsW = 1440; wp.boundsH = 2560;
            wp.orientedWidthMm = 336.0; wp.orientedHeightMm = 597.0;
            winTopo.displays = { wp };
        }

        // 初始 3 屏布局：Win 竖屏 (600.1, -102.3) + Mac 横屏 (936.1, -5.0) + Mac 内置屏 [Primary] (1535.4, 139.6)
        PeerProtocol::UnifiedWorkspaceLayout initial{};
        initial.v = PeerProtocol::kProtocolVersion;
        initial.updatedAtMs = 1765757020000;
        initial.updatedByHostId = "win-host";
        {
            PeerProtocol::UnifiedDisplayPlacement winP{};
            winP.hostId = "win-host"; winP.hostOs = "windows"; winP.displayKey = "win-portrait";
            winP.isPrimary = true; winP.rotationDegrees = 90;
            winP.widthMm = 336.0; winP.heightMm = 597.0;
            winP.logicalW = 1440.0; winP.logicalH = 2560.0;
            winP.xMm = 600.1; winP.yMm = -102.3;

            PeerProtocol::UnifiedDisplayPlacement macExt{};
            macExt.hostId = "mac-host"; macExt.hostOs = "macos"; macExt.displayKey = "mac-ext";
            macExt.isPrimary = false;
            macExt.widthMm = 599.3; macExt.heightMm = 337.1;
            macExt.logicalW = 2560.0; macExt.logicalH = 1440.0;
            macExt.xMm = 936.1; macExt.yMm = -5.0;

            PeerProtocol::UnifiedDisplayPlacement macBuiltin{};
            macBuiltin.hostId = "mac-host"; macBuiltin.hostOs = "macos"; macBuiltin.displayKey = "mac-builtin";
            macBuiltin.isBuiltin = true; macBuiltin.isPrimary = true;
            macBuiltin.widthMm = 302.0; macBuiltin.heightMm = 196.0;
            macBuiltin.logicalW = 1512.0; macBuiltin.logicalH = 982.0;
            macBuiltin.xMm = 1535.4; macBuiltin.yMm = 139.6;

            initial.displays = { winP, macExt, macBuiltin };
        }

        // Mac 盒盖：仅剩 Mac 横屏
        PeerProtocol::PeerHostTopology macClosed{};
        macClosed.hostId = "mac-host";
        macClosed.hostName = "MacBook Pro";
        macClosed.os = "macos";
        macClosed.activeDisplayCount = 1;
        {
            PeerProtocol::PeerDisplayDescriptor me{};
            me.displayKey = "mac-ext";
            me.isActive = true; me.isPrimary = true;
            me.boundsX = 0; me.boundsY = 0; me.boundsW = 2560; me.boundsH = 1440;
            me.orientedWidthMm = 599.3; me.orientedHeightMm = 337.1;
            macClosed.displays = { me };
        }

        auto afterClose = PeerLayout::SynthesizeOrMergeUnifiedLayout(
            initial, winTopo, macClosed, initial.updatedAtMs + 100, false);
        EXPECT_EQ(afterClose.displays.size(), 2u);
        auto const* winClosed = findDisp(afterClose, "win-host", "win-portrait");
        auto const* macExtClosed = findDisp(afterClose, "mac-host", "mac-ext");
        EXPECT_TRUE(winClosed != nullptr && macExtClosed != nullptr);
        EXPECT_NEAR(winClosed->xMm, 600.1, 0.1);
        EXPECT_NEAR(winClosed->yMm, -102.3, 0.1);
        EXPECT_NEAR(macExtClosed->xMm, 936.1, 0.1);
        EXPECT_NEAR(macExtClosed->yMm, -5.0, 0.1);

        // Mac 开盖：Mac 内置屏 [Primary] 回归（Mac 横屏在内置屏左侧，y 偏移 (-724.5/982)*196 = -144.6 mm）
        PeerProtocol::PeerHostTopology macReopen{};
        macReopen.hostId = "mac-host";
        macReopen.hostName = "MacBook Pro";
        macReopen.os = "macos";
        macReopen.activeDisplayCount = 2;
        {
            PeerProtocol::PeerDisplayDescriptor mb{};
            mb.displayKey = "mac-builtin";
            mb.isActive = true; mb.isBuiltin = true; mb.isPrimary = true;
            mb.boundsX = 0; mb.boundsY = 0; mb.boundsW = 1512; mb.boundsH = 982;
            mb.orientedWidthMm = 302.0; mb.orientedHeightMm = 196.0;

            PeerProtocol::PeerDisplayDescriptor me{};
            me.displayKey = "mac-ext";
            me.isActive = true; me.isPrimary = false;
            me.boundsX = -2560; me.boundsY = -724.5; me.boundsW = 2560; me.boundsH = 1440;
            me.orientedWidthMm = 599.3; me.orientedHeightMm = 337.1;

            macReopen.displays = { mb, me };
        }

        auto afterReopen = PeerLayout::SynthesizeOrMergeUnifiedLayout(
            afterClose, winTopo, macReopen, initial.updatedAtMs + 200, false);
        EXPECT_EQ(afterReopen.displays.size(), 3u);
        auto const* winRe = findDisp(afterReopen, "win-host", "win-portrait");
        auto const* macExtRe = findDisp(afterReopen, "mac-host", "mac-ext");
        auto const* macBuiltinRe = findDisp(afterReopen, "mac-host", "mac-builtin");
        EXPECT_TRUE(winRe != nullptr && macExtRe != nullptr && macBuiltinRe != nullptr);
        EXPECT_NEAR(winRe->xMm, 600.1, 0.1);
        EXPECT_NEAR(winRe->yMm, -102.3, 0.1);
        EXPECT_NEAR(macExtRe->xMm, 936.1, 0.1);
        EXPECT_NEAR(macExtRe->yMm, -5.0, 0.1);
        EXPECT_NEAR(macBuiltinRe->xMm, 1535.4, 0.1);
        // 跨 PPI OS 重叠中点反推: me.boundsY=-724.5 -> ovOs=[0,715.5], yRefOs=357.75 -> me 相对 mb yMm=-181.9 -> mb=-5+181.9=176.9
        EXPECT_NEAR(macBuiltinRe->yMm, 176.9, 0.2);

        // 额外场景：回归对端屏位于存活对端屏左侧，必须准确落在左侧而非被放到最右侧
        PeerProtocol::UnifiedWorkspaceLayout leftExisting{};
        leftExisting.v = PeerProtocol::kProtocolVersion;
        leftExisting.updatedAtMs = 1765757030000;
        leftExisting.updatedByHostId = "win-host";
        {
            PeerProtocol::UnifiedDisplayPlacement winP{};
            winP.hostId = "win-host"; winP.hostOs = "windows"; winP.displayKey = "win-portrait";
            winP.isPrimary = true;
            winP.widthMm = 336.0; winP.heightMm = 597.0;
            winP.logicalW = 1440.0; winP.logicalH = 2560.0;
            winP.xMm = 0.0; winP.yMm = 0.0;

            PeerProtocol::UnifiedDisplayPlacement macExt{};
            macExt.hostId = "mac-host"; macExt.hostOs = "macos"; macExt.displayKey = "mac-ext";
            macExt.isPrimary = true;
            macExt.widthMm = 599.3; macExt.heightMm = 337.1;
            macExt.logicalW = 2560.0; macExt.logicalH = 1440.0;
            macExt.xMm = 900.0; macExt.yMm = 100.0;

            leftExisting.displays = { winP, macExt };
        }

        PeerProtocol::PeerHostTopology macReopenLeft{};
        macReopenLeft.hostId = "mac-host";
        macReopenLeft.hostName = "MacBook Pro";
        macReopenLeft.os = "macos";
        macReopenLeft.activeDisplayCount = 2;
        {
            PeerProtocol::PeerDisplayDescriptor mb{};
            mb.displayKey = "mac-builtin";
            mb.isActive = true; mb.isBuiltin = true; mb.isPrimary = true;
            mb.boundsX = 0; mb.boundsY = 0; mb.boundsW = 1512; mb.boundsH = 982;
            mb.orientedWidthMm = 302.0; mb.orientedHeightMm = 196.0;

            // Mac 横屏在内置屏右侧 => 回归的 Mac 内置屏应落在 Mac 横屏左侧 (x = 900 - 302 = 598.0)
            PeerProtocol::PeerDisplayDescriptor me{};
            me.displayKey = "mac-ext";
            me.isActive = true; me.isPrimary = false;
            me.boundsX = 1512; me.boundsY = -200; me.boundsW = 2560; me.boundsH = 1440;
            me.orientedWidthMm = 599.3; me.orientedHeightMm = 337.1;

            macReopenLeft.displays = { mb, me };
        }

        auto afterLeftReopen = PeerLayout::SynthesizeOrMergeUnifiedLayout(
            leftExisting, winTopo, macReopenLeft, leftExisting.updatedAtMs + 100, false);
        EXPECT_EQ(afterLeftReopen.displays.size(), 3u);
        auto const* macExtLeft = findDisp(afterLeftReopen, "mac-host", "mac-ext");
        auto const* macBuiltinLeft = findDisp(afterLeftReopen, "mac-host", "mac-builtin");
        EXPECT_TRUE(macExtLeft != nullptr && macBuiltinLeft != nullptr);
        EXPECT_NEAR(macExtLeft->xMm, 900.0, 0.1);
        EXPECT_NEAR(macExtLeft->yMm, 100.0, 0.1);
        // 内置屏右缘紧贴 Mac 横屏左缘 (598.0 + 302.0 == 900.0)
        EXPECT_NEAR(macBuiltinLeft->xMm, 598.0, 0.1);
        // 跨 PPI OS 重叠中点反推: ovOs=[0,982], yRefOs=491 -> yRefMm=98 -> me 相对 mb yMm=-63.8 -> mb=100+63.8=163.8
        EXPECT_NEAR(macBuiltinLeft->yMm, 163.8, 0.2);
    }

    // 12. advertisedEndpoints 往返、旧版 JSON 兼容与线协议字段名
    void TestAdvertisedEndpointsRoundTripAndCompat()
    {
        PeerProtocol::PeerHostTopology topo{};
        topo.hostId = "win-host-01";
        topo.hostName = "Moker-PC";
        topo.localTransport = "wired";
        topo.localLinkLocal = true;

        // 空列表：序列化不得出现 advertisedEndpoints 键（与旧版逐字节一致）
        std::string legacyJson = PeerProtocol::SerializePeerHostTopology(topo);
        EXPECT_TRUE(legacyJson.find("advertisedEndpoints") == std::string::npos);
        auto legacyParsed = PeerProtocol::ParsePeerHostTopology(legacyJson);
        EXPECT_TRUE(legacyParsed.has_value());
        EXPECT_TRUE(legacyParsed->advertisedEndpoints.empty());

        PeerProtocol::PeerAdvertisedEndpoint ll{};
        ll.ip = "fe80::cd7:3884:9aec:e673";
        ll.family = "ipv6";
        ll.transport = "wired";
        ll.isLinkLocal = true;
        PeerProtocol::PeerAdvertisedEndpoint wifi{};
        wifi.ip = "192.168.3.53";
        wifi.family = "ipv4";
        wifi.transport = "wifi";
        wifi.ctrlPort = 50000;
        wifi.bulkPort = 50001;
        topo.advertisedEndpoints = { ll, wifi };

        std::string json = PeerProtocol::SerializePeerHostTopology(topo);
        EXPECT_TRUE(json.find("\"advertisedEndpoints\"") != std::string::npos);
        EXPECT_TRUE(json.find("\"isLinkLocal\":true") != std::string::npos);
        EXPECT_TRUE(json.find("\"ctrlPort\":49528") != std::string::npos);
        EXPECT_TRUE(json.find("\"bulkPort\":49529") != std::string::npos);
        EXPECT_TRUE(json.find("\"transport\":\"wired\"") != std::string::npos);
        auto parsed = PeerProtocol::ParsePeerHostTopology(json);
        EXPECT_TRUE(parsed.has_value());
        EXPECT_TRUE(parsed->advertisedEndpoints.size() == 2);
        EXPECT_TRUE(parsed->advertisedEndpoints[0] == ll);
        EXPECT_TRUE(parsed->advertisedEndpoints[1] == wifi);
        EXPECT_TRUE(*parsed == topo);

        // 缺省 ports / 非法 family 容错；缺少 ip 的条目被丢弃
        std::string sparse =
            R"({"hostId":"mac-1","advertisedEndpoints":[{"ip":"169.254.9.9","isLinkLocal":true,"transport":"Ethernet"},{"family":"ipv4"},{"ip":"fe80::1","family":"bogus"}]})";
        auto sp = PeerProtocol::ParsePeerHostTopology(sparse);
        EXPECT_TRUE(sp.has_value());
        EXPECT_TRUE(sp->advertisedEndpoints.size() == 2);
        EXPECT_EQ(sp->advertisedEndpoints[0].family, "ipv4");
        EXPECT_EQ(sp->advertisedEndpoints[0].transport, "wired");
        EXPECT_EQ(sp->advertisedEndpoints[0].ctrlPort, PeerProtocol::kTcpControlPort);
        EXPECT_EQ(sp->advertisedEndpoints[0].bulkPort, PeerProtocol::kTcpBulkPort);
        EXPECT_EQ(sp->advertisedEndpoints[1].family, "ipv6");
    }

    // 13. 严格介质分级：健康有线绝不降级到 Wi-Fi；Wi-Fi -> 有线、有线 LAN -> 有线直连升轨
    void TestStrictMediumTierNoDowngrade()
    {
        EXPECT_EQ(PeerLayout::kEndpointStaleTimeoutMs, static_cast<uint64_t>(6500));
        // 纯函数
        EXPECT_TRUE(!PeerLayout::ShouldSwitchActiveConnection(true, false, false, false));
        EXPECT_TRUE(!PeerLayout::ShouldSwitchActiveConnection(true, true, true, false));
        EXPECT_TRUE(!PeerLayout::ShouldSwitchActiveConnection(true, true, false, false, true, 5000.0, 100.0));
        EXPECT_TRUE(PeerLayout::ShouldSwitchActiveConnection(false, false, true, false));
        EXPECT_TRUE(PeerLayout::ShouldSwitchActiveConnection(true, false, true, true));
        EXPECT_TRUE(!PeerLayout::ShouldSwitchActiveConnection(true, false, true, false, true, 1000.0, 900.0));
        EXPECT_TRUE(PeerLayout::ShouldSwitchActiveConnection(true, false, true, false, true, 2000.0, 1000.0));
        // 活跃连接已不健康：允许回退无线
        EXPECT_TRUE(PeerLayout::ShouldSwitchActiveConnection(true, true, false, false, false));

        // 选择器：有线 RTT 劣于 Wi-Fi 也不得被 Wi-Fi 替换
        PeerLayout::EndpointSelector sel;
        sel.UpsertBeacon("10.10.10.1", 49528, 49529, false, true, 1000);
        sel.RecordRttSample("10.10.10.1", 9000.0, 1010);
        bool switched = false;
        auto best = sel.SelectBest(1020, &switched);
        EXPECT_TRUE(best.has_value() && best->ip == "10.10.10.1");

        sel.UpsertBeacon("192.168.3.64", 49528, 49529, false, false, 1030);
        for (int i = 0; i < 4; ++i) sel.RecordRttSample("192.168.3.64", 300.0, 1040 + i * 10);
        sel.UpsertBeacon("10.10.10.1", 49528, 49529, false, true, 1100);
        best = sel.SelectBest(1110, &switched);
        EXPECT_TRUE(best.has_value() && !switched);
        EXPECT_EQ(best->ip, "10.10.10.1");

        // 有线 LAN -> 有线直连升轨（连续 2 次健康探测后）
        sel.UpsertBeacon("169.254.7.7", 49528, 49529, true, true, 1200);
        sel.RecordRttSample("169.254.7.7", 8000.0, 1210);
        best = sel.SelectBest(1220, &switched);
        EXPECT_TRUE(!switched);
        sel.RecordRttSample("169.254.7.7", 8000.0, 1230);
        best = sel.SelectBest(1240, &switched);
        EXPECT_TRUE(switched && best->ip == "169.254.7.7");

        // 放宽后的 stale 阈值：有线 beacon 静默 5s（< 6.5s）仍存活，不会被 Wi-Fi 取代
        sel.UpsertBeacon("192.168.3.64", 49528, 49529, false, false, 6000);
        best = sel.SelectBest(6200, &switched);
        EXPECT_TRUE(best.has_value() && !switched && best->ip == "169.254.7.7");
        // 有线端点失效（拔线）后立即回退无线
        sel.MarkEndpointFailed("169.254.7.7");
        sel.MarkEndpointFailed("10.10.10.1");
        best = sel.SelectBest(6300, &switched);
        EXPECT_TRUE(best.has_value() && switched && best->ip == "192.168.3.64");

        // 全新选择：Wi-Fi 低延迟不得压过有线（介质层级优先）
        PeerLayout::EndpointSelector cold;
        cold.UpsertBeacon("192.168.3.64", 49528, 49529, false, false, 100);
        cold.RecordRttSample("192.168.3.64", 100.0, 110);
        cold.UpsertBeacon("10.10.10.1", 49528, 49529, false, true, 100);
        cold.RecordRttSample("10.10.10.1", 5000.0, 110);
        best = cold.SelectBest(120, &switched);
        EXPECT_TRUE(best.has_value() && best->ip == "10.10.10.1");
    }

    // 14. 0x14 CalibrationStateSync JSON & 0x15 CalibrationCursorSync 16B Big-Endian Exact Vector
    void TestCalibrationWireCodecsAndExactHexVectors()
    {
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::CalibrationStateSync), 0x14u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::CalibrationCursorSync), 0x15u);

        // 0x14 JSON round-trip (all 4 reasons + calibrationId > INT32_MAX)
        for (std::string const& reason : { std::string("user_start"), std::string("user_commit"), std::string("user_cancel"), std::string("abort_safety") })
        {
            PeerProtocol::CalibrationStateSyncPayload state{};
            state.v = 2;
            state.calibrationId = 0x80000042u;
            state.active = (reason == "user_start");
            state.initiatorHostId = "mac-host-01";
            state.activeDriverHostId = "win-host-02";
            state.tsMs = 1770000123456LL;
            state.reason = reason;

            std::string json = PeerProtocol::SerializeCalibrationStateSync(state);
            auto parsed = PeerProtocol::ParseCalibrationStateSync(json);
            EXPECT_TRUE(parsed.has_value());
            EXPECT_TRUE(*parsed == state);
        }

        // Cross-platform exact 16B BE hex vector #1 (100% identical to macOS Swift)
        PeerProtocol::CalibrationCursorSyncPayload cursor1{};
        cursor1.calibrationId = 0x12345678u;
        cursor1.visible = true;
        cursor1.dragging = true;
        cursor1.cursorXMm = 612.5f;
        cursor1.cursorYMm = -42.25f;
        auto raw1 = PeerProtocol::EncodeCalibrationCursorSync(cursor1);
        EXPECT_EQ(raw1.size(), 16u);
        EXPECT_EQ(PeerProtocol::BytesToHex(raw1), std::string("123456780300000044192000c2290000"));
        auto dec1 = PeerProtocol::DecodeCalibrationCursorSync(raw1);
        EXPECT_TRUE(dec1.has_value());
        EXPECT_TRUE(*dec1 == cursor1);

        // Cross-platform exact 16B BE hex vector #2
        PeerProtocol::CalibrationCursorSyncPayload cursor2{};
        cursor2.calibrationId = 0xDEADBEEFu;
        cursor2.visible = false;
        cursor2.dragging = true;
        cursor2.cursorXMm = 0.0f;
        cursor2.cursorYMm = 1024.75f;
        auto raw2 = PeerProtocol::EncodeCalibrationCursorSync(cursor2);
        EXPECT_EQ(PeerProtocol::BytesToHex(raw2), std::string("deadbeef020000000000000044801800"));
        auto dec2 = PeerProtocol::DecodeCalibrationCursorSync(raw2);
        EXPECT_TRUE(dec2.has_value());
        EXPECT_TRUE(*dec2 == cursor2);

        // Reject invalid lengths & NaN
        std::vector<uint8_t> shortBuf(15, 0);
        std::vector<uint8_t> longBuf(17, 0);
        EXPECT_TRUE(!PeerProtocol::DecodeCalibrationCursorSync(shortBuf).has_value());
        EXPECT_TRUE(!PeerProtocol::DecodeCalibrationCursorSync(longBuf).has_value());
        std::array<uint8_t, 16> nanBuf = {
            0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00,
            0x7F, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
        };
        EXPECT_TRUE(!PeerProtocol::DecodeCalibrationCursorSync(nanBuf).has_value());
    }

    // 15. 4-Screen Full-Seam Resolution & Red/Blue Complement Border Slicing
    void TestFourScreenFullSeamsAndComplementBorders()
    {
        PeerProtocol::PeerDisplayDescriptor macBuiltin{};
        macBuiltin.displayKey = "mac-builtin";
        macBuiltin.name = "MacBook Pro";
        macBuiltin.boundsX = 0; macBuiltin.boundsY = 0; macBuiltin.boundsW = 1728; macBuiltin.boundsH = 1117;
        macBuiltin.pixelWidth = 3456; macBuiltin.pixelHeight = 2234; macBuiltin.scaleFactor = 2.0;
        macBuiltin.orientedWidthMm = 344.7; macBuiltin.orientedHeightMm = 223.4;
        macBuiltin.isActive = true; macBuiltin.isBuiltin = true; macBuiltin.isPrimary = true;

        PeerProtocol::PeerDisplayDescriptor macExt{};
        macExt.displayKey = "mac-ext";
        macExt.name = "Mac 27U";
        macExt.pnpId = "XMI27B3"; macExt.serialNumber = 101;
        macExt.boundsX = 1728; macExt.boundsY = -563; macExt.boundsW = 2560; macExt.boundsH = 1440;
        macExt.pixelWidth = 5120; macExt.pixelHeight = 2880; macExt.scaleFactor = 2.0;
        macExt.orientedWidthMm = 597.0; macExt.orientedHeightMm = 336.0;
        macExt.isActive = true;

        PeerProtocol::PeerDisplayDescriptor winPort{};
        winPort.displayKey = "win-portrait";
        winPort.name = "Win Portrait";
        winPort.pnpId = "DEL2701"; winPort.serialNumber = 201;
        winPort.boundsX = 0; winPort.boundsY = 0; winPort.boundsW = 2160; winPort.boundsH = 3840;
        winPort.pixelWidth = 2160; winPort.pixelHeight = 3840; winPort.scaleFactor = 1.5; winPort.rotationDegrees = 90;
        winPort.orientedWidthMm = 336.0; winPort.orientedHeightMm = 597.0;
        winPort.isActive = true; winPort.isPrimary = true;

        PeerProtocol::PeerDisplayDescriptor winLand{};
        winLand.displayKey = "win-land";
        winLand.name = "Win Landscape";
        winLand.pnpId = "DEL2702"; winLand.serialNumber = 202;
        winLand.boundsX = 2160; winLand.boundsY = 480; winLand.boundsW = 3840; winLand.boundsH = 2160;
        winLand.pixelWidth = 3840; winLand.pixelHeight = 2160; winLand.scaleFactor = 1.75;
        winLand.orientedWidthMm = 597.0; winLand.orientedHeightMm = 336.0;
        winLand.isActive = true;

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-1"; macTopo.hostName = "MacBook Pro"; macTopo.os = "macos";
        macTopo.activeDisplayCount = 2; macTopo.displays = { macBuiltin, macExt };

        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-1"; winTopo.hostName = "Moker-PC"; winTopo.os = "windows";
        winTopo.activeDisplayCount = 2; winTopo.displays = { winPort, winLand };

        PeerProtocol::UnifiedWorkspaceLayout layout{};
        layout.updatedAtMs = 5000;
        layout.updatedByHostId = "mac-1";
        layout.displays = {
            PeerProtocol::UnifiedDisplayPlacement{ "mac-1", "macos", "MacBook Pro", "mac-builtin", "", 0, "MacBook Pro", true, true, 0, 344.7, 223.4, 1728, 1117, 0.0, 112.6, "" },
            PeerProtocol::UnifiedDisplayPlacement{ "mac-1", "macos", "MacBook Pro", "mac-ext", "XMI27B3", 101, "Mac 27U", false, false, 0, 597.0, 336.0, 2560, 1440, 344.7, 0.0, "" },
            PeerProtocol::UnifiedDisplayPlacement{ "win-1", "windows", "Moker-PC", "win-portrait", "DEL2701", 201, "Win Portrait", false, true, 90, 336.0, 597.0, 2160, 3840, 941.7, -130.5, "" },
            PeerProtocol::UnifiedDisplayPlacement{ "win-1", "windows", "Moker-PC", "win-land", "DEL2702", 202, "Win Landscape", false, false, 0, 597.0, 336.0, 3840, 2160, 1277.7, 0.0, "" },
        };

        auto resolved = PeerLayout::ResolveAllWorkspaceSeams(layout, winTopo, macTopo);
        EXPECT_EQ(resolved.seams.size(), 3u);
        EXPECT_EQ(resolved.borders.size(), 4u);

        auto findSeam = [&](std::string_view id) -> PeerLayout::WorkspaceSeamDescriptor const* {
            for (auto const& s : resolved.seams)
            {
                if (s.seamId == id) return &s;
            }
            return nullptr;
        };

        auto const* intraMac = findSeam("mac-1#mac-builtin:right->mac-1#mac-ext:left");
        auto const* crossMid = findSeam("mac-1#mac-ext:right->win-1#win-portrait:left");
        auto const* intraWin = findSeam("win-1#win-portrait:right->win-1#win-land:left");
        EXPECT_TRUE(intraMac != nullptr && intraMac->kind == PeerLayout::WorkspaceSeamKind::IntraHost);
        EXPECT_TRUE(crossMid != nullptr && crossMid->kind == PeerLayout::WorkspaceSeamKind::CrossHost);
        EXPECT_TRUE(intraWin != nullptr && intraWin->kind == PeerLayout::WorkspaceSeamKind::IntraHost);
        EXPECT_NEAR(intraMac->OverlapLengthMm(), 223.4, 0.01);
        EXPECT_NEAR(crossMid->OverlapLengthMm(), 336.0, 0.01);
        EXPECT_NEAR(intraWin->OverlapLengthMm(), 336.0, 0.01);

        struct ExpectedSpan { char const* host; char const* key; double w; double h; };
        ExpectedSpan spans[] = {
            { "mac-1", "mac-builtin", 1728.0, 1117.0 },
            { "mac-1", "mac-ext", 2560.0, 1440.0 },
            { "win-1", "win-portrait", 2160.0, 3840.0 },
            { "win-1", "win-land", 3840.0, 2160.0 },
        };
        for (auto const& sp : spans)
        {
            auto const* border = resolved.FindBorder(sp.host, sp.key);
            EXPECT_TRUE(border != nullptr);
            std::pair<PeerLayout::AdjacencyEdge, double> edges[] = {
                { PeerLayout::AdjacencyEdge::Left, sp.h },
                { PeerLayout::AdjacencyEdge::Right, sp.h },
                { PeerLayout::AdjacencyEdge::Top, sp.w },
                { PeerLayout::AdjacencyEdge::Bottom, sp.w },
            };
            for (auto const& [edge, span] : edges)
            {
                auto const& segs = border->SegmentsFor(edge);
                EXPECT_TRUE(!segs.empty());
                EXPECT_NEAR(segs.front().startLogical, 0.0, 1e-6);
                EXPECT_NEAR(segs.back().endLogical, span, 1e-6);
                double sumLen = 0.0;
                for (size_t k = 0; k < segs.size(); ++k)
                {
                    EXPECT_TRUE(segs[k].endLogical > segs[k].startLogical);
                    EXPECT_TRUE(segs[k].startLogical >= 0.0 && segs[k].endLogical <= span + 1e-6);
                    EXPECT_EQ(segs[k].isBlueSeam, segs[k].seamId.has_value());
                    if (k > 0)
                    {
                        EXPECT_NEAR(segs[k].startLogical, segs[k - 1].endLogical, 1e-9);
                    }
                    sumLen += (segs[k].endLogical - segs[k].startLogical);
                }
                EXPECT_NEAR(sumLen, span, 1e-6);
            }
        }

        auto const* macExtBorder = resolved.FindBorder("mac-1", "mac-ext");
        EXPECT_EQ(macExtBorder->left.size(), 2u);
        EXPECT_TRUE(!macExtBorder->left[0].isBlueSeam && macExtBorder->left[1].isBlueSeam);
        EXPECT_NEAR(macExtBorder->left[0].endLogical, (112.6 / 336.0) * 1440.0, 0.05);

        auto const* winPortBorder = resolved.FindBorder("win-1", "win-portrait");
        EXPECT_EQ(winPortBorder->left.size(), 3u);
        EXPECT_TRUE(!winPortBorder->left[0].isBlueSeam && winPortBorder->left[1].isBlueSeam && !winPortBorder->left[2].isBlueSeam);
        EXPECT_NEAR(winPortBorder->left[1].startLogical, (130.5 / 597.0) * 3840.0, 0.05);
        EXPECT_NEAR(winPortBorder->left[1].endLogical, (466.5 / 597.0) * 3840.0, 0.05);
        EXPECT_EQ(winPortBorder->right.size(), 3u);
    }

    // 16. ApplySeamTangentDelta + PushOverlappingDisplaysOutward + Mixed DPI Projection & No-EDID DPI Fallback
    void TestSeamTangentDeltaAndMixedDpiProjection()
    {
        PeerProtocol::UnifiedWorkspaceLayout layout{};
        layout.updatedAtMs = 6000;
        layout.updatedByHostId = "mac-1";
        layout.displays = {
            PeerProtocol::UnifiedDisplayPlacement{ "mac-1", "macos", "Mac", "mac-main", "", 0, "Mac Main", false, true, 0, 500.0, 300.0, 2560, 1440, 0.0, 0.0, "" },
            PeerProtocol::UnifiedDisplayPlacement{ "win-1", "windows", "Win", "win-side", "", 0, "Win Side", false, true, 0, 500.0, 300.0, 2560, 1440, 500.0, 0.0, "" },
            PeerProtocol::UnifiedDisplayPlacement{ "win-1", "windows", "Win", "win-below", "", 0, "Win Below", false, false, 0, 500.0, 300.0, 1920, 1080, 500.0, 300.0, "" },
        };

        auto shifted = PeerLayout::ApplySeamTangentDelta(
            layout, "mac-1#mac-main:right->win-1#win-side:left", 50.0, "mac-1");
        EXPECT_NEAR(shifted.displays[0].xMm, 0.0, 0.05);
        EXPECT_NEAR(shifted.displays[0].yMm, 0.0, 0.05);
        EXPECT_NEAR(shifted.displays[1].xMm, 500.0, 0.05);
        EXPECT_NEAR(shifted.displays[1].yMm, 50.0, 0.05);
        EXPECT_NEAR(shifted.displays[2].yMm, 350.0, 0.05);

        for (size_t i = 0; i + 1 < shifted.displays.size(); ++i)
        {
            for (size_t j = i + 1; j < shifted.displays.size(); ++j)
            {
                auto const& a = shifted.displays[i];
                auto const& b = shifted.displays[j];
                double ox = std::min(a.RightMm(), b.RightMm()) - std::max(a.xMm, b.xMm);
                double oy = std::min(a.BottomMm(), b.BottomMm()) - std::max(a.yMm, b.yMm);
                EXPECT_TRUE(!(ox > 1.0 && oy > 1.0));
            }
        }

        // Horizontal seam tangent delta + min-overlap clamp
        PeerProtocol::UnifiedWorkspaceLayout hLayout{};
        hLayout.updatedAtMs = 7000;
        hLayout.updatedByHostId = "mac-1";
        hLayout.displays = {
            PeerProtocol::UnifiedDisplayPlacement{ "mac-1", "macos", "Mac", "top", "", 0, "Top", false, true, 0, 500.0, 300.0, 2560, 1440, 0.0, 0.0, "" },
            PeerProtocol::UnifiedDisplayPlacement{ "win-1", "windows", "Win", "bottom", "", 0, "Bottom", false, true, 0, 500.0, 300.0, 2560, 1440, 0.0, 300.0, "" },
        };
        auto hShifted = PeerLayout::ApplySeamTangentDelta(
            hLayout, "mac-1#top:bottom->win-1#bottom:top", 75.5, "mac-1");
        EXPECT_NEAR(hShifted.displays[1].xMm, 75.5, 0.05);
        EXPECT_NEAR(hShifted.displays[1].yMm, 300.0, 0.05);
        auto hClamped = PeerLayout::ApplySeamTangentDelta(
            hLayout, "mac-1#top:bottom->win-1#bottom:top", 9999.0, "mac-1");
        EXPECT_NEAR(hClamped.displays[1].xMm, 480.0, 0.05);

        // Mixed DPI (macOS 2.0x pt <-> Win 150%/175% px) mm <-> logical projection error < 1.0 & MapAnchorToPeer isomorphism
        PeerProtocol::PeerDisplayDescriptor macDesc{};
        macDesc.displayKey = "mac-retina";
        macDesc.boundsX = -2560; macDesc.boundsY = -360; macDesc.boundsW = 2560; macDesc.boundsH = 1440;
        macDesc.scaleFactor = 2.0; macDesc.orientedWidthMm = 597.0; macDesc.orientedHeightMm = 336.0;
        PeerProtocol::UnifiedDisplayPlacement macPlace{ "mac-1", "macos", "Mac", "mac-retina", "", 0, "Mac 27U", false, false, 0, 597.0, 336.0, 2560, 1440, 0.0, 0.0, "" };

        PeerProtocol::PeerDisplayDescriptor win150Desc{};
        win150Desc.displayKey = "win-150";
        win150Desc.boundsX = 0; win150Desc.boundsY = 0; win150Desc.boundsW = 2560; win150Desc.boundsH = 1440;
        win150Desc.scaleFactor = 1.5; win150Desc.orientedWidthMm = 597.0; win150Desc.orientedHeightMm = 336.0;
        PeerProtocol::UnifiedDisplayPlacement win150Place{ "win-1", "windows", "Win", "win-150", "", 0, "Win 150%", false, true, 0, 597.0, 336.0, 2560, 1440, 597.0, -42.0, "" };

        PeerProtocol::PeerDisplayDescriptor win175Desc{};
        win175Desc.displayKey = "win-175";
        win175Desc.boundsX = 2560; win175Desc.boundsY = 120; win175Desc.boundsW = 3840; win175Desc.boundsH = 2160;
        win175Desc.scaleFactor = 1.75; win175Desc.orientedWidthMm = 597.0; win175Desc.orientedHeightMm = 336.0;
        PeerProtocol::UnifiedDisplayPlacement win175Place{ "win-1", "windows", "Win", "win-175", "", 0, "Win 175%", false, false, 0, 597.0, 336.0, 3840, 2160, 1194.0, 30.0, "" };

        auto checkRoundTrip = [&](PeerProtocol::PeerDisplayDescriptor const& d, PeerProtocol::UnifiedDisplayPlacement const& p, PeerLayout::Point2D pt) {
            auto mm = PeerLayout::LogicalPointToPhysicalMm(d, p, pt);
            auto back = PeerLayout::PhysicalMmToLogicalPoint(d, p, mm);
            EXPECT_NEAR(back.x, pt.x, 1.0);
            EXPECT_NEAR(back.y, pt.y, 1.0);

            PeerProtocol::CalibrationCursorSyncPayload wire{ 7u, true, false, static_cast<float>(mm.x), static_cast<float>(mm.y) };
            auto dec = PeerProtocol::DecodeCalibrationCursorSync(PeerProtocol::EncodeCalibrationCursorSync(wire));
            EXPECT_TRUE(dec.has_value());
            auto backWire = PeerLayout::PhysicalMmToLogicalPoint(d, p, { dec->cursorXMm, dec->cursorYMm });
            EXPECT_NEAR(backWire.x, pt.x, 1.0);
            EXPECT_NEAR(backWire.y, pt.y, 1.0);
        };
        checkRoundTrip(macDesc, macPlace, { -1280.0, 360.0 });
        checkRoundTrip(win150Desc, win150Place, { 1920.0, 987.0 });
        checkRoundTrip(win175Desc, win175Place, { 4123.0, 1650.0 });

        // Exact isomorphism with MapAnchorToPeer
        for (double macY : { -360.0, 0.0, 360.0, 720.0, 1079.0 })
        {
            PeerLayout::Point2D edgePt{ macDesc.boundsX + macDesc.boundsW - 1.0, macY };
            auto expected = PeerLayout::MapAnchorToPeer(
                macDesc, win150Desc, PeerLayout::AdjacencyEdge::Right,
                win150Place.yMm - macPlace.yMm, edgePt.x, edgePt.y);
            auto mm = PeerLayout::LogicalPointToPhysicalMm(macDesc, macPlace, edgePt);
            auto projected = PeerLayout::PhysicalMmToLogicalPoint(win150Desc, win150Place, mm);
            EXPECT_NEAR(projected.y, expected.y, 1e-6);
        }

        // Verify no-EDID DPI fallback formula fixes 3840x2160 @ 150% (144 DPI) & 175% (168 DPI)
        auto [w150, h150] = SystemDisplay::ComputeFallbackSizeMmFromDpi(3840, 2160, 144, 144);
        EXPECT_NEAR(w150, (3840.0 / 144.0) * 25.4, 1e-6);
        EXPECT_NEAR(h150, (2160.0 / 144.0) * 25.4, 1e-6);
        auto [w175, h175] = SystemDisplay::ComputeFallbackSizeMmFromDpi(3840, 2160, 168, 168);
        EXPECT_NEAR(w175, (3840.0 / 168.0) * 25.4, 1e-6);
        EXPECT_NEAR(h175, (2160.0 / 168.0) * 25.4, 1e-6);
        auto [wFallback, hFallback] = SystemDisplay::ComputeFallbackSizeMmFromDpi(1920, 1080, 0, 0);
        EXPECT_NEAR(wFallback, (1920.0 / 96.0) * 25.4, 1e-6);
        EXPECT_NEAR(hFallback, (1080.0 / 96.0) * 25.4, 1e-6);
    }

    void TestCalibrationHotzoneSignOriginFastPathAndTrayPod()
    {
        // 1. TrayProtocol POD & Command range invariant
        static_assert(std::is_trivially_copyable_v<TrayProtocol::Snapshot>);
        EXPECT_TRUE(static_cast<UINT>(TrayProtocol::Command::SetScreenCalibration) >= static_cast<UINT>(TrayProtocol::Command::Refresh));
        EXPECT_TRUE(static_cast<UINT>(TrayProtocol::Command::SetScreenCalibration) < static_cast<UINT>(TrayProtocol::Command::Exit));
        TrayProtocol::Snapshot snap{};
        EXPECT_TRUE(!snap.screenCalibrationActive);
        EXPECT_TRUE(!snap.screenCalibrationIsInitiator);

        // 2. 0x14 LWW concurrent start arbitration
        EXPECT_TRUE(Calibration::ShouldAcceptRemoteCalibrationStart(false, 1000, "win-a", 500, "mac-a"));
        EXPECT_TRUE(Calibration::ShouldAcceptRemoteCalibrationStart(true, 1000, "win-a", 1001, "mac-a"));
        EXPECT_TRUE(!Calibration::ShouldAcceptRemoteCalibrationStart(true, 1000, "win-a", 999, "mac-z"));
        EXPECT_TRUE(Calibration::ShouldAcceptRemoteCalibrationStart(true, 1000, "host-a", 1000, "host-b"));
        EXPECT_TRUE(!Calibration::ShouldAcceptRemoteCalibrationStart(true, 1000, "host-b", 1000, "host-a"));

        // 3. Anti-DDC-drop fast path: origin-only shift (including sorted order swap) vs resolution/topology change
        SystemDisplay::DisplayInfo d1{};
        d1.stableKey = L"DISPLAY#XMI27B3#1";
        d1.gdiDeviceName = L"\\\\.\\DISPLAY1";
        d1.bounds = { 0, 0, 3840, 2160 };
        d1.pixelWidth = 3840;
        d1.pixelHeight = 2160;
        d1.rotationDegrees = 0;

        SystemDisplay::DisplayInfo d2{};
        d2.stableKey = L"DISPLAY#DEL1234#2";
        d2.gdiDeviceName = L"\\\\.\\DISPLAY2";
        d2.bounds = { 3840, 0, 5760, 1080 };
        d2.pixelWidth = 1920;
        d2.pixelHeight = 1080;
        d2.rotationDegrees = 0;

        std::vector<SystemDisplay::DisplayInfo> prev{ d1, d2 };
        EXPECT_TRUE(!Calibration::IsOriginOnlyDisplayChange(prev, prev)); // no move

        auto d2Moved = d2;
        d2Moved.bounds = { -1920, 240, 0, 1320 }; // moved left of primary -> sort order swaps!
        std::vector<SystemDisplay::DisplayInfo> shifted{ d2Moved, d1 };
        EXPECT_TRUE(Calibration::IsOriginOnlyDisplayChange(prev, shifted));

        auto d2Resized = d2Moved;
        d2Resized.bounds = { -2560, 240, 0, 1680 };
        EXPECT_TRUE(!Calibration::IsOriginOnlyDisplayChange(prev, { d2Resized, d1 }));

        auto d2Rotated = d2Moved;
        d2Rotated.rotationDegrees = 90;
        EXPECT_TRUE(!Calibration::IsOriginOnlyDisplayChange(prev, { d2Rotated, d1 }));
        EXPECT_TRUE(!Calibration::IsOriginOnlyDisplayChange(prev, { d1 }));

        // 4. Blue seam hotzone hit-test, Done pill priority passthrough, tangent drag sign on fixed & moving displays
        PeerProtocol::UnifiedWorkspaceLayout layout{};
        layout.displays = {
            PeerProtocol::UnifiedDisplayPlacement{ "win-1", "windows", "Win", "win-main", "", 0, "Main", false, true, 0, 600.0, 300.0, 2400.0, 1200.0, 0.0, 0.0, "" },
            PeerProtocol::UnifiedDisplayPlacement{ "win-1", "windows", "Win", "win-side", "", 0, "Side", false, false, 0, 400.0, 200.0, 1600.0, 800.0, 600.0, 50.0, "" },
        };
        PeerProtocol::PeerHostTopology localTopo{};
        localTopo.hostId = "win-1";
        localTopo.os = "windows";
        PeerProtocol::PeerDisplayDescriptor descA{};
        descA.displayKey = "win-main"; descA.boundsX = 0; descA.boundsY = 0; descA.boundsW = 2400; descA.boundsH = 1200;
        descA.orientedWidthMm = 600; descA.orientedHeightMm = 300; descA.isActive = true; descA.isPrimary = true;
        PeerProtocol::PeerDisplayDescriptor descB{};
        descB.displayKey = "win-side"; descB.boundsX = 2400; descB.boundsY = 200; descB.boundsW = 1600; descB.boundsH = 800;
        descB.orientedWidthMm = 400; descB.orientedHeightMm = 200; descB.isActive = true; descB.isPrimary = false;
        localTopo.displays = { descA, descB };

        auto res = PeerLayout::ResolveAllWorkspaceSeams(layout, localTopo, std::nullopt);
        EXPECT_EQ(res.seams.size(), 1u);

        Calibration::OverlayScene scene{};
        scene.active = true;
        scene.isInitiator = true;
        scene.localHostId = "win-1";
        scene.initiatorHostId = "win-1";
        scene.seams = res.seams;
        scene.hasVerticalBlueSeam = true;

        Calibration::LocalDisplayCalibrationSurfaceSpec specA{};
        specA.gdiDeviceName = L"\\\\.\\DISPLAY1";
        specA.displayKey = "win-main";
        specA.hostId = "win-1";
        specA.boundsPx = { 0, 0, 2400, 1200 };
        specA.dpiScale = 1.5; // 14 DIP -> 21 px hotzone
        specA.isPrimary = true;
        specA.descriptor = descA;
        specA.placement = layout.displays[0];
        specA.border = *res.FindBorder("win-1", "win-main");

        Calibration::LocalDisplayCalibrationSurfaceSpec specB{};
        specB.gdiDeviceName = L"\\\\.\\DISPLAY2";
        specB.displayKey = "win-side";
        specB.hostId = "win-1";
        specB.boundsPx = { 2400, 200, 4000, 1000 };
        specB.dpiScale = 1.0; // 14 DIP -> 14 px hotzone
        specB.isPrimary = false;
        specB.descriptor = descB;
        specB.placement = layout.displays[1];
        specB.border = *res.FindBorder("win-1", "win-side");
        scene.displays = { specA, specB };

        // Overlap on Main right edge is y in [50..250] mm -> [200..1000] px
        // Hit inside blue right edge (10px inward, y=500): hits!
        auto hitA = Calibration::HitTestBlueSeamHotzone(scene, layout, 2390, 500, Calibration::ScreenRectPx{});
        EXPECT_TRUE(hitA.has_value());
        EXPECT_EQ(hitA->seamId, res.seams[0].seamId);
        EXPECT_NEAR(hitA->tangentSign, 1.0, 1e-6); // Main is fixed -> +1

        // Red segment on Main right edge (y=50 < 200): must NOT hit!
        auto missRed = Calibration::HitTestBlueSeamHotzone(scene, layout, 2390, 50, Calibration::ScreenRectPx{});
        EXPECT_TRUE(!missRed.has_value());

        // Outside 32 DIP (48px @ 150%) core rail AND away from midpoint handle (y=260, mid=600) on Main (56px inward): must NOT hit!
        auto missDeep = Calibration::HitTestBlueSeamHotzone(scene, layout, 2343, 260, Calibration::ScreenRectPx{});
        EXPECT_TRUE(!missDeep.has_value());

        // Done pill priority passthrough: even if overlapping hotzone, Done pill suppresses hit!
        Calibration::ScreenRectPx donePill{ 2380, 480, 2400, 520 };
        auto passDone = Calibration::HitTestBlueSeamHotzone(scene, layout, 2390, 500, donePill);
        EXPECT_TRUE(!passDone.has_value());

        // Hit on Side left edge (moving display): tangentSign must be -1.0!
        auto hitB = Calibration::HitTestBlueSeamHotzone(scene, layout, 2405, 500, Calibration::ScreenRectPx{});
        EXPECT_TRUE(hitB.has_value());
        EXPECT_NEAR(hitB->tangentSign, -1.0, 1e-6);

        // Verify direct manipulation physics: dragging DOWN (+20mm) on Main shifts Main's blue start down by +20mm
        auto afterDragA = PeerLayout::ApplySeamTangentDelta(layout, hitA->seamId, 20.0 * hitA->tangentSign, "win-1");
        EXPECT_NEAR(afterDragA.displays[1].yMm, 70.0, 1e-6);
        // Dragging DOWN (+20mm) on Side (moving display) shifts Side's yMm by -20mm so overlap on Side shifts down
        auto afterDragB = PeerLayout::ApplySeamTangentDelta(layout, hitB->seamId, 20.0 * hitB->tangentSign, "win-1");
        EXPECT_NEAR(afterDragB.displays[1].yMm, 30.0, 1e-6);

        // 5. Guide line physical span check & mm badge formatting
        auto guideInRange = Calibration::ComputeGuideLinePositionPx(specB, { 700.0, 150.0 }, 3, PeerLayout::WorkspaceSeamAxis::Vertical);
        EXPECT_TRUE(guideInRange.has_value());
        EXPECT_EQ(*guideInRange, 200 + 400 - 1); // midpoint of specB (200..1000) minus 3/2

        auto guideOutOfRange = Calibration::ComputeGuideLinePositionPx(specB, { 100.0, 10.0 }, 3, PeerLayout::WorkspaceSeamAxis::Vertical);
        EXPECT_TRUE(!guideOutOfRange.has_value()); // y=10mm is above Side's top (50mm)

        EXPECT_TRUE(Calibration::FormatDeltaMmBadgeText(18.4) == L"+18 mm");
        EXPECT_TRUE(Calibration::FormatDeltaMmBadgeText(-12.2) == L"-12 mm");
        EXPECT_TRUE(Calibration::FormatDeltaMmBadgeText(0.0) == L"0 mm");
    }

    // 18. 跨 PPI 原点投影与 Mac 引擎逐项同构 + 逆向 ConvertHostTopologyToMmPlacements 闭环误差 < 2mm
    void TestProjectHostDisplaysToOsOriginsCrossPpiMatchesMacEngine()
    {
        PeerProtocol::UnifiedWorkspaceLayout layout{};
        layout.v = 2;
        layout.updatedAtMs = 99000;
        layout.updatedByHostId = "mac-host";
        layout.displays = {
            PeerProtocol::UnifiedDisplayPlacement{
                "mac-host", "macos", "MacBook Pro", "mac-id-1", "APP0001", 1, "Built-in",
                true, true, 0, 301.2, 195.6, 1512.0, 982.0, 0.0, -54.9, "" },
            PeerProtocol::UnifiedDisplayPlacement{
                "mac-host", "macos", "MacBook Pro", "mac-id-3", "XMI27B3", 3, "Mi 27",
                false, false, 0, 599.3, 340.2, 2560.0, 1440.0, -599.3, -195.1, "" },
        };

        std::vector<PeerLayout::OsDisplayTarget> targets = {
            { "mac-id-1", "APP0001", 1, 1512, 982, true },
            { "mac-id-3", "XMI27B3", 3, 2560, 1440, false },
        };

        auto projected = PeerLayout::ProjectHostDisplaysToOsOrigins(layout, "mac-host", targets);
        EXPECT_EQ(projected.size(), 2u);
        EXPECT_EQ(projected[0].displayKey, "mac-id-1");
        EXPECT_EQ(projected[0].osX, 0);
        EXPECT_EQ(projected[0].osY, 0);
        EXPECT_EQ(projected[1].displayKey, "mac-id-3");
        EXPECT_EQ(projected[1].osX, -2560);
        EXPECT_EQ(projected[1].osY, -516);

        // 逆向 OS -> mm 拓扑反推闭环校验：误差 < 2.0 mm
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-host";
        macTopo.hostName = "MacBook Pro";
        macTopo.os = "macos";
        macTopo.activeDisplayCount = 2;

        PeerProtocol::PeerDisplayDescriptor d1{};
        d1.displayKey = "mac-id-1"; d1.isActive = true; d1.isBuiltin = true; d1.isPrimary = true;
        d1.boundsX = 0.0; d1.boundsY = 0.0; d1.boundsW = 1512.0; d1.boundsH = 982.0;
        d1.orientedWidthMm = 301.2; d1.orientedHeightMm = 195.6;

        PeerProtocol::PeerDisplayDescriptor d3{};
        d3.displayKey = "mac-id-3"; d3.isActive = true; d3.isPrimary = false;
        d3.boundsX = static_cast<double>(projected[1].osX);
        d3.boundsY = static_cast<double>(projected[1].osY);
        d3.boundsW = 2560.0; d3.boundsH = 1440.0;
        d3.orientedWidthMm = 599.3; d3.orientedHeightMm = 340.2;
        macTopo.displays = { d1, d3 };

        auto roundTripped = PeerLayout::ConvertHostTopologyToMmPlacements(macTopo, 0.0, -54.9);
        EXPECT_EQ(roundTripped.size(), 2u);
        EXPECT_NEAR(roundTripped[1].xMm, -599.3, 0.2);
        EXPECT_TRUE(std::fabs(roundTripped[1].yMm - (-195.1)) < 2.0);
    }

    // 19. CrossHost 蓝缝拖动整机刚体平移保护同机多屏相对间距；IntraHost 仅单独移动单屏
    void TestApplySeamTangentDeltaCrossHostRigidBodyPreservesIntraHostSpacing()
    {
        PeerProtocol::UnifiedWorkspaceLayout layout{};
        layout.updatedAtMs = 10000;
        layout.updatedByHostId = "mac-1";
        layout.displays = {
            PeerProtocol::UnifiedDisplayPlacement{ "mac-1", "macos", "Mac", "mac-main", "", 0, "Mac Main", true, true, 0, 300.0, 200.0, 1512, 982, 0.0, 0.0, "" },
            PeerProtocol::UnifiedDisplayPlacement{ "mac-1", "macos", "Mac", "mac-ext", "", 0, "Mac Ext", false, false, 0, 500.0, 300.0, 2560, 1440, 300.0, -50.0, "" },
            PeerProtocol::UnifiedDisplayPlacement{ "win-1", "windows", "Win", "win-left", "", 0, "Win Left", false, true, 0, 400.0, 300.0, 2560, 1440, 800.0, 0.0, "" },
            PeerProtocol::UnifiedDisplayPlacement{ "win-1", "windows", "Win", "win-right", "", 0, "Win Right", false, false, 0, 400.0, 300.0, 2560, 1440, 1200.0, 80.0, "" },
            PeerProtocol::UnifiedDisplayPlacement{ "win-1", "windows", "Win", "win-above", "", 0, "Win Above", false, false, 0, 400.0, 300.0, 2560, 1440, 800.0, -300.0, "" },
        };

        // CrossHost 拖动 +40mm：
        // - win-left 与仅挂在 win-left 下游的 win-right 同步刚体平移 +40mm，相对间距 80mm 100% 保持；
        // - mac-main / mac-ext 不动；
        // - win-above 因与 mac-ext 直接共享 50mm 蓝缝 (y in [-50, 0])，在单根蓝缝连通图割点隔离下归属 anchoredSet，保持 y=-300 不被撕裂。
        auto crossShifted = PeerLayout::ApplySeamTangentDelta(
            layout, "mac-1#mac-ext:right->win-1#win-left:left", 40.0, "mac-1");
        EXPECT_NEAR(crossShifted.displays[0].yMm, 0.0, 0.05);
        EXPECT_NEAR(crossShifted.displays[1].yMm, -50.0, 0.05);
        EXPECT_NEAR(crossShifted.displays[2].yMm, 40.0, 0.05);
        EXPECT_NEAR(crossShifted.displays[3].yMm, 120.0, 0.05);
        EXPECT_NEAR(crossShifted.displays[4].yMm, -300.0, 0.05);
        EXPECT_NEAR(crossShifted.displays[3].yMm - crossShifted.displays[2].yMm, 80.0, 0.05);

        // IntraHost 拖动 -25mm：仅副屏 win-right 单独移动，主屏 win-left 与另一副屏 win-above 不变
        auto intraShifted = PeerLayout::ApplySeamTangentDelta(
            layout, "win-1#win-left:right->win-1#win-right:left", -25.0, "mac-1");
        EXPECT_NEAR(intraShifted.displays[2].yMm, 0.0, 0.05);
        EXPECT_NEAR(intraShifted.displays[3].yMm, 55.0, 0.05);
        EXPECT_NEAR(intraShifted.displays[4].yMm, -300.0, 0.05);
    }

    // 19b. 单根锚点屏 + 蓝缝连通图下游子树平移：三明治拓扑、4 屏链与 2x2 环路割点隔离
    void TestSingleRootSeamSubtreeSandwichChainAndCycle()
    {
        auto findSeam = [](PeerLayout::WorkspaceSeamResolution const& res,
                             std::string const& hostA, std::string const& keyA,
                             std::string const& hostB, std::string const& keyB)
            -> PeerLayout::WorkspaceSeamDescriptor const* {
            for (auto const& s : res.seams)
            {
                bool const fwd = (s.anchorHostId == hostA && s.anchorDisplayKey == keyA
                                  && s.targetHostId == hostB && s.targetDisplayKey == keyB);
                bool const rev = (s.anchorHostId == hostB && s.anchorDisplayKey == keyB
                                  && s.targetHostId == hostA && s.targetDisplayKey == keyA);
                if (fwd || rev) return &s;
            }
            return nullptr;
        };

        // 1. 三明治拓扑：Mac竖屏(L) —[e1]— Win横屏(M, Win主屏) —[e2]— Mac内置屏(R, Mac主屏)
        {
            PeerProtocol::UnifiedWorkspaceLayout sandwich{};
            sandwich.updatedAtMs = 11000;
            sandwich.updatedByHostId = "win-1";
            sandwich.displays = {
                PeerProtocol::UnifiedDisplayPlacement{ "mac-1", "macos", "Mac", "mac-port", "", 0, "Mac Port", false, false, 90, 336.0, 597.0, 1440.0, 2560.0, 0.0, -130.0, "" },
                PeerProtocol::UnifiedDisplayPlacement{ "win-1", "windows", "Win", "win-land", "", 0, "Win Land", false, true, 0, 597.0, 336.0, 3840.0, 2160.0, 336.0, 0.0, "" },
                PeerProtocol::UnifiedDisplayPlacement{ "mac-1", "macos", "Mac", "mac-builtin", "", 0, "Mac Builtin", true, true, 0, 301.2, 195.6, 1512.0, 982.0, 933.0, 100.0, "" },
            };

            auto const res = PeerLayout::ResolveAllWorkspaceSeams(sandwich, std::nullopt, std::nullopt);
            auto const* e1 = findSeam(res, "mac-1", "mac-port", "win-1", "win-land");
            auto const* e2 = findSeam(res, "win-1", "win-land", "mac-1", "mac-builtin");
            EXPECT_TRUE(e1 != nullptr && e2 != nullptr);

            // Win 发起 (root = M)：拖 e1 仅动 L；拖 e2 仅动 R；切向方向符号与固定/移动侧严格一致
            auto const winE1 = PeerLayout::ApplySeamTangentDelta(sandwich, e1->seamId, 40.0, "win-1");
            EXPECT_NEAR(winE1.displays[0].yMm, -90.0, 0.05);
            EXPECT_NEAR(winE1.displays[1].yMm, 0.0, 0.05);
            EXPECT_NEAR(winE1.displays[2].yMm, 100.0, 0.05);
            EXPECT_NEAR(Calibration::ComputeSeamDragTangentSign(sandwich, *e1, "win-1", "win-land", "win-1"), 1.0, 1e-6);
            EXPECT_NEAR(Calibration::ComputeSeamDragTangentSign(sandwich, *e1, "mac-1", "mac-port", "win-1"), -1.0, 1e-6);

            auto const winE2 = PeerLayout::ApplySeamTangentDelta(sandwich, e2->seamId, -25.0, "win-1");
            EXPECT_NEAR(winE2.displays[0].yMm, -130.0, 0.05);
            EXPECT_NEAR(winE2.displays[1].yMm, 0.0, 0.05);
            EXPECT_NEAR(winE2.displays[2].yMm, 75.0, 0.05);
            EXPECT_NEAR(Calibration::ComputeSeamDragTangentSign(sandwich, *e2, "win-1", "win-land", "win-1"), 1.0, 1e-6);
            EXPECT_NEAR(Calibration::ComputeSeamDragTangentSign(sandwich, *e2, "mac-1", "mac-builtin", "win-1"), -1.0, 1e-6);

            // Mac 发起 (root = R)：拖 e2 动 {M, L}（R 不动，e1 相对偏移保持）
            auto const macE2 = PeerLayout::ApplySeamTangentDelta(sandwich, e2->seamId, 35.0, "mac-1");
            EXPECT_NEAR(macE2.displays[2].yMm, 100.0, 0.05);
            EXPECT_NEAR(macE2.displays[1].yMm, 35.0, 0.05);
            EXPECT_NEAR(macE2.displays[0].yMm, -95.0, 0.05);
            EXPECT_NEAR(macE2.displays[1].yMm - macE2.displays[0].yMm, 130.0, 0.05);
            EXPECT_NEAR(Calibration::ComputeSeamDragTangentSign(sandwich, *e2, "mac-1", "mac-builtin", "mac-1"), 1.0, 1e-6);
            EXPECT_NEAR(Calibration::ComputeSeamDragTangentSign(sandwich, *e2, "win-1", "win-land", "mac-1"), -1.0, 1e-6);

            // Mac 发起下再拖 e1：仅动 L（R 与 M 不动，e2 相对对齐 100% 保持）
            auto const macE2ThenE1 = PeerLayout::ApplySeamTangentDelta(macE2, e1->seamId, 60.0, "mac-1");
            EXPECT_NEAR(macE2ThenE1.displays[2].yMm, 100.0, 0.05);
            EXPECT_NEAR(macE2ThenE1.displays[1].yMm, 35.0, 0.05);
            EXPECT_NEAR(macE2ThenE1.displays[0].yMm, -35.0, 0.05);
            EXPECT_NEAR(macE2ThenE1.displays[2].yMm - macE2ThenE1.displays[1].yMm,
                        macE2.displays[2].yMm - macE2.displays[1].yMm, 0.05);
            EXPECT_NEAR(Calibration::ComputeSeamDragTangentSign(macE2, *e1, "win-1", "win-land", "mac-1"), 1.0, 1e-6);
            EXPECT_NEAR(Calibration::ComputeSeamDragTangentSign(macE2, *e1, "mac-1", "mac-port", "mac-1"), -1.0, 1e-6);

            // 验证 L 独立平移后，Mac 侧 ProjectHostDisplaysToOsOrigins 生成更新后的闭隙 OS 原点
            std::vector<PeerLayout::OsDisplayTarget> const macTargets = {
                { "mac-builtin", "APPA04E", 1, 1512, 982, true },
                { "mac-port", "RTK2A33", 4354, 1440, 2560, false },
            };
            auto const projBefore = PeerLayout::ProjectHostDisplaysToOsOrigins(macE2, "mac-1", macTargets);
            auto const projAfter = PeerLayout::ProjectHostDisplaysToOsOrigins(macE2ThenE1, "mac-1", macTargets);
            EXPECT_EQ(projBefore.size(), 2u);
            EXPECT_EQ(projAfter.size(), 2u);
            EXPECT_EQ(projBefore[0].osX, 0);
            EXPECT_EQ(projBefore[0].osY, 0);
            EXPECT_EQ(projAfter[0].osX, 0);
            EXPECT_EQ(projAfter[0].osY, 0);
            EXPECT_EQ(projBefore[1].osX, -1440);
            EXPECT_EQ(projAfter[1].osX, -1440);
            EXPECT_TRUE(projAfter[1].osY > projBefore[1].osY);
            // mac-port 垂直范围完全覆盖 mac-builtin ([100, 295.6])，公共参考线 yRefMm 恒定，
            // 故 mac-port 下移 +60mm 在 OS 投影上对应按 mac-port 自身比例 (60 / 597) * 2560 ≈ +257 px。
            EXPECT_NEAR(static_cast<double>(projAfter[1].osY - projBefore[1].osY),
                        (60.0 / 597.0) * 2560.0, 2.0);
        }

        // 2. 4 屏链：Win1 —[e1]— Win2(Win主屏) —[e2]— Mac1(Mac主屏) —[e3]— Mac2（Mac 发起 root = Mac1）
        {
            PeerProtocol::UnifiedWorkspaceLayout chain{};
            chain.updatedAtMs = 12000;
            chain.updatedByHostId = "mac-1";
            chain.displays = {
                PeerProtocol::UnifiedDisplayPlacement{ "win-1", "windows", "Win", "win-1", "", 0, "Win 1", false, false, 0, 400.0, 300.0, 1920.0, 1080.0, 0.0, 0.0, "" },
                PeerProtocol::UnifiedDisplayPlacement{ "win-1", "windows", "Win", "win-2", "", 0, "Win 2", false, true, 0, 400.0, 300.0, 1920.0, 1080.0, 400.0, 0.0, "" },
                PeerProtocol::UnifiedDisplayPlacement{ "mac-1", "macos", "Mac", "mac-1", "", 0, "Mac 1", false, true, 0, 400.0, 300.0, 1920.0, 1080.0, 800.0, 0.0, "" },
                PeerProtocol::UnifiedDisplayPlacement{ "mac-1", "macos", "Mac", "mac-2", "", 0, "Mac 2", false, false, 0, 400.0, 300.0, 1920.0, 1080.0, 1200.0, 0.0, "" },
            };
            auto const res = PeerLayout::ResolveAllWorkspaceSeams(chain, std::nullopt, std::nullopt);
            auto const* e1 = findSeam(res, "win-1", "win-1", "win-1", "win-2");
            auto const* e2 = findSeam(res, "win-1", "win-2", "mac-1", "mac-1");
            auto const* e3 = findSeam(res, "mac-1", "mac-1", "mac-1", "mac-2");
            EXPECT_TRUE(e1 != nullptr && e2 != nullptr && e3 != nullptr);

            auto const afterE2 = PeerLayout::ApplySeamTangentDelta(chain, e2->seamId, 50.0, "mac-1");
            EXPECT_NEAR(afterE2.displays[0].yMm, 50.0, 0.05);
            EXPECT_NEAR(afterE2.displays[1].yMm, 50.0, 0.05);
            EXPECT_NEAR(afterE2.displays[2].yMm, 0.0, 0.05);
            EXPECT_NEAR(afterE2.displays[3].yMm, 0.0, 0.05);

            auto const afterE1 = PeerLayout::ApplySeamTangentDelta(chain, e1->seamId, -30.0, "mac-1");
            EXPECT_NEAR(afterE1.displays[0].yMm, -30.0, 0.05);
            EXPECT_NEAR(afterE1.displays[1].yMm, 0.0, 0.05);
            EXPECT_NEAR(afterE1.displays[2].yMm, 0.0, 0.05);
            EXPECT_NEAR(afterE1.displays[3].yMm, 0.0, 0.05);

            auto const afterE3 = PeerLayout::ApplySeamTangentDelta(chain, e3->seamId, 40.0, "mac-1");
            EXPECT_NEAR(afterE3.displays[0].yMm, 0.0, 0.05);
            EXPECT_NEAR(afterE3.displays[1].yMm, 0.0, 0.05);
            EXPECT_NEAR(afterE3.displays[2].yMm, 0.0, 0.05);
            EXPECT_NEAR(afterE3.displays[3].yMm, 40.0, 0.05);
        }

        // 3. 2x2 环路：A(root) — B / C — D，拖 (A, B) 仅动 B，D 留在 anchoredSet
        {
            PeerProtocol::UnifiedWorkspaceLayout cycle{};
            cycle.updatedAtMs = 13000;
            cycle.updatedByHostId = "win-1";
            cycle.displays = {
                PeerProtocol::UnifiedDisplayPlacement{ "win-1", "windows", "Win", "A", "", 0, "A", false, true, 0, 400.0, 300.0, 1920.0, 1080.0, 0.0, 0.0, "" },
                PeerProtocol::UnifiedDisplayPlacement{ "win-1", "windows", "Win", "B", "", 0, "B", false, false, 0, 400.0, 300.0, 1920.0, 1080.0, 400.0, 0.0, "" },
                PeerProtocol::UnifiedDisplayPlacement{ "mac-1", "macos", "Mac", "C", "", 0, "C", false, true, 0, 400.0, 300.0, 1920.0, 1080.0, 0.0, 300.0, "" },
                PeerProtocol::UnifiedDisplayPlacement{ "mac-1", "macos", "Mac", "D", "", 0, "D", false, false, 0, 400.0, 300.0, 1920.0, 1080.0, 400.0, 300.0, "" },
            };
            auto const res = PeerLayout::ResolveAllWorkspaceSeams(cycle, std::nullopt, std::nullopt);
            auto const* ab = findSeam(res, "win-1", "A", "win-1", "B");
            EXPECT_TRUE(ab != nullptr);

            auto const fm = PeerLayout::ResolveSeamFixedAndMovingSubtree(cycle, *ab, "win-1", &res.seams);
            EXPECT_TRUE(fm.valid);
            EXPECT_EQ(fm.rootIdx, 0u);
            EXPECT_EQ(fm.fixedIdx, 0u);
            EXPECT_EQ(fm.movingIdx, 1u);
            EXPECT_EQ(fm.movingSubtree.size(), 1u);
            EXPECT_EQ(fm.movingSubtree[0], 1u);

            auto const afterAB = PeerLayout::ApplySeamTangentDelta(cycle, ab->seamId, -30.0, "win-1");
            EXPECT_NEAR(afterAB.displays[0].yMm, 0.0, 0.05);
            EXPECT_NEAR(afterAB.displays[1].yMm, -30.0, 0.05);
            EXPECT_NEAR(afterAB.displays[2].yMm, 300.0, 0.05);
            EXPECT_NEAR(afterAB.displays[3].yMm, 300.0, 0.05);
        }
    }

    // 双侧聚光在混合 DPI、不同屏幕高度和物理边框间隙下都与准线共用一个中心。
    void TestCalibrationSpotlightGeometry()
    {
        using namespace Calibration;
        PeerProtocol::UnifiedWorkspaceLayout layout{};
        layout.displays = {
            { "a", "windows", "", "center", "", 0, "", false, true, 0, 600, 300, 2400, 1200, 0, 0, "" },
            { "b", "macos", "", "side", "", 0, "", false, true, 0, 400, 200, 1600, 800, 615, 50, "" },
            { "a", "windows", "", "upper", "", 0, "", false, false, 0, 600, 300, 2400, 1200, 0, -300, "" },
        };
        auto resolution = PeerLayout::ResolveAllWorkspaceSeams(layout, {}, std::nullopt);
        OverlayScene scene{};
        scene.active = true;
        scene.seams = resolution.seams;
        scene.CacheSeamEdges(layout);
        EXPECT_EQ(scene.seams.size(), 2u);
        auto display = [&](size_t index, ScreenRectPx bounds, double scale) {
            LocalDisplayCalibrationSurfaceSpec d{};
            d.placement = layout.displays[index];
            d.hostId = d.placement.hostId;
            d.displayKey = d.placement.displayKey;
            d.dpiScale = scale;
            d.boundsPx = bounds;
            d.border = *resolution.FindBorder(d.hostId, d.displayKey);
            return d;
        };
        auto main = display(0, { 0, 0, 2400, 1200 }, 1.75);
        auto side = display(1, { 2400, 200, 4000, 1000 }, 1.0);
        auto upper = display(2, { 0, -1200, 2400, 0 }, 1.5);
        auto focus = ResolveSeamSpotlight(scene, { 582, 100 });
        EXPECT_TRUE(focus.seam && focus.seam->axis == PeerLayout::WorkspaceSeamAxis::Vertical);
        EXPECT_NEAR(focus.strength, 0.5, 1e-6);
        EXPECT_NEAR(ResolveSeamSpotlight(scene, { 633, 100 }).strength, 0.5, 1e-6);
        EXPECT_NEAR(ResolveSeamSpotlight(scene, { 598, 100 }).strength, 1.0, 1e-6);
        EXPECT_TRUE(!ResolveSeamSpotlight(scene, { 572, 100 }).seam);
        EXPECT_TRUE(ResolveSeamSpotlight(scene, { 599, 250.49 }).seam);
        EXPECT_TRUE(!ResolveSeamSpotlight(scene, { 599, 250.51 }).seam);
        EXPECT_TRUE(!ResolveSeamSpotlight(scene, { 599, 251 }).seam);
        auto a = ComputeSpotlightPlacement(main, *focus.seam, 201, false);
        auto b = ComputeSpotlightPlacement(side, *focus.seam, 201, false);
        EXPECT_TRUE(a && b);
        EXPECT_EQ(a->x + a->width, main.boundsPx.right);
        EXPECT_EQ(b->x, side.boundsPx.left);
        EXPECT_EQ(a->y, 200);
        EXPECT_EQ(a->y + a->height / 2 - a->source.top, 201);
        EXPECT_EQ(b->y + b->height / 2 - b->source.top, 201);
        EXPECT_TRUE(!ComputeSpotlightPlacement(upper, *focus.seam, 201, false));
        auto narrow = ComputeSpotlightPlacement(side, *focus.seam, 999, true);
        EXPECT_TRUE(narrow && narrow->height < b->height && narrow->width < b->width);
        EXPECT_EQ(narrow->y + narrow->source.Height(), side.boundsPx.bottom);
        auto horizontal = ResolveSeamSpotlight(scene, { 500, -2 });
        EXPECT_TRUE(horizontal.seam && horizontal.seam->axis == PeerLayout::WorkspaceSeamAxis::Horizontal);
        auto top = ComputeSpotlightPlacement(main, *horizontal.seam, 2000, false);
        auto bottom = ComputeSpotlightPlacement(upper, *horizontal.seam, 2000, false);
        EXPECT_TRUE(top && bottom);
        EXPECT_EQ(top->y, 0);
        EXPECT_EQ(bottom->y + bottom->height, 0);
        EXPECT_EQ(top->x + top->width / 2, bottom->x + bottom->width / 2);
        scene.draggingSeamId = focus.seam->seamId;
        EXPECT_TRUE(!ResolveSeamSpotlight(scene, { 500, -2 }).seam);
        scene.active = false;
        EXPECT_TRUE(!ResolveSeamSpotlight(scene, { 598, 100 }).seam);
    }

    // 20. 复合蓝边抓取热区：核心轨 32 DIP ∪ 中点手柄 64×104 DIP，32..76 DIP 非手柄外围淡晕区绝不误拦截
    void TestScreenCalibrationHotzoneCompositeCoreRailAndHandle()
    {
        EXPECT_NEAR(Calibration::kEdgeStripThicknessDip, 76.0, 1e-6);
        EXPECT_NEAR(Calibration::kBlueHotzoneDip, 32.0, 1e-6);
        EXPECT_NEAR(Calibration::kBlueHandleDepthDip, 64.0, 1e-6);
        EXPECT_NEAR(Calibration::kBlueHandleLengthDip, 104.0, 1e-6);
        EXPECT_NEAR(Calibration::kGuideLineThicknessDip, 4.0, 1e-6);
        EXPECT_NEAR(Calibration::kDonePillTopMarginDip, 84.0, 1e-6);
        EXPECT_NEAR(Calibration::kDragBadgeEdgeInsetDip, 86.0, 1e-6);

        PeerProtocol::UnifiedWorkspaceLayout layout{};
        layout.displays = {
            PeerProtocol::UnifiedDisplayPlacement{ "win-1", "windows", "Win", "win-main", "", 0, "Main", false, true, 0, 600.0, 300.0, 2400.0, 1200.0, 0.0, 0.0, "" },
            PeerProtocol::UnifiedDisplayPlacement{ "win-1", "windows", "Win", "win-side", "", 0, "Side", false, false, 0, 400.0, 200.0, 1600.0, 800.0, 600.0, 50.0, "" },
        };
        PeerProtocol::PeerHostTopology localTopo{};
        localTopo.hostId = "win-1";
        localTopo.os = "windows";
        PeerProtocol::PeerDisplayDescriptor descA{};
        descA.displayKey = "win-main"; descA.boundsX = 0; descA.boundsY = 0; descA.boundsW = 2400; descA.boundsH = 1200;
        descA.orientedWidthMm = 600; descA.orientedHeightMm = 300; descA.isActive = true; descA.isPrimary = true;
        PeerProtocol::PeerDisplayDescriptor descB{};
        descB.displayKey = "win-side"; descB.boundsX = 2400; descB.boundsY = 200; descB.boundsW = 1600; descB.boundsH = 800;
        descB.orientedWidthMm = 400; descB.orientedHeightMm = 200; descB.isActive = true; descB.isPrimary = false;
        localTopo.displays = { descA, descB };

        auto res = PeerLayout::ResolveAllWorkspaceSeams(layout, localTopo, std::nullopt);
        EXPECT_EQ(res.seams.size(), 1u);

        Calibration::OverlayScene scene{};
        scene.active = true;
        scene.isInitiator = true;
        scene.localHostId = "win-1";
        scene.initiatorHostId = "win-1";
        scene.seams = res.seams;
        scene.hasVerticalBlueSeam = true;

        Calibration::LocalDisplayCalibrationSurfaceSpec specA{};
        specA.gdiDeviceName = L"\\\\.\\DISPLAY1";
        specA.displayKey = "win-main";
        specA.hostId = "win-1";
        specA.boundsPx = { 0, 0, 2400, 1200 };
        specA.dpiScale = 1.0; // 1 DIP == 1 px
        specA.isPrimary = true;
        specA.descriptor = descA;
        specA.placement = layout.displays[0];
        specA.border = *res.FindBorder("win-1", "win-main");
        scene.displays = { specA };

        // Right edge blue segment is y in [200..1000], midpoint y = 600, length = 800 DIP (>= 96 DIP full handle)
        // 1. Core rail [0..32 DIP] off-midpoint (dist=30, y=260): HITS + boundsPx populated
        auto coreHit = Calibration::HitTestBlueSeamHotzone(scene, layout, 2399 - 30, 260, Calibration::ScreenRectPx{});
        EXPECT_TRUE(coreHit.has_value());
        EXPECT_TRUE(coreHit->boundsPx == specA.boundsPx);
        EXPECT_EQ(coreHit->edge, PeerLayout::AdjacencyEdge::Right);

        // 2. Midpoint handle [32..64 DIP] × [600-52..600+52] (dist=56, y=600 & y=650): HITS
        auto handleCenterHit = Calibration::HitTestBlueSeamHotzone(scene, layout, 2399 - 56, 600, Calibration::ScreenRectPx{});
        EXPECT_TRUE(handleCenterHit.has_value());
        auto handleEdgeHit = Calibration::HitTestBlueSeamHotzone(scene, layout, 2399 - 60, 650, Calibration::ScreenRectPx{});
        EXPECT_TRUE(handleEdgeHit.has_value());

        // 3. Outer fade zone (dist=48 in 32..64 DIP, off-midpoint y=260): MUST NOT intercept
        auto fadeOffMidMiss = Calibration::HitTestBlueSeamHotzone(scene, layout, 2399 - 48, 260, Calibration::ScreenRectPx{});
        EXPECT_TRUE(!fadeOffMidMiss.has_value());

        // 4. Outer fade zone beyond handle depth (dist=70 in 64..76 DIP, even at midpoint y=600): MUST NOT intercept
        auto fadeTooDeepMiss = Calibration::HitTestBlueSeamHotzone(scene, layout, 2399 - 70, 600, Calibration::ScreenRectPx{});
        EXPECT_TRUE(!fadeTooDeepMiss.has_value());

        // 5. Done pill priority passthrough even over midpoint handle
        Calibration::ScreenRectPx donePill{ 2330, 580, 2400, 620 };
        auto donePass = Calibration::HitTestBlueSeamHotzone(scene, layout, 2399 - 56, 600, donePill);
        EXPECT_TRUE(!donePass.has_value());

        // 6. Short blue seam (< 36 DIP): core rail hits, outer handle does NOT exist
        auto tinyScene = scene;
        tinyScene.displays[0].border.right = {
            PeerLayout::DisplayEdgeSegment{ 0.0, 585.0, false, std::nullopt },
            PeerLayout::DisplayEdgeSegment{ 585.0, 615.0, true, res.seams[0].seamId },
            PeerLayout::DisplayEdgeSegment{ 615.0, 1200.0, false, std::nullopt },
        };
        auto tinyCoreHit = Calibration::HitTestBlueSeamHotzone(tinyScene, layout, 2399 - 20, 600, Calibration::ScreenRectPx{});
        EXPECT_TRUE(tinyCoreHit.has_value());
        auto tinyOuterMiss = Calibration::HitTestBlueSeamHotzone(tinyScene, layout, 2399 - 45, 600, Calibration::ScreenRectPx{});
        EXPECT_TRUE(!tinyOuterMiss.has_value());

        // A captured handle stays visible as the overlap shrinks. The
        // shorter seam does not gain a larger idle hit target on release.
        EXPECT_NEAR(Calibration::VernierHandleScale(120.0, true), 1.0, 1e-6);
        EXPECT_NEAR(Calibration::VernierHandleScale(48.0, true), 0.5, 1e-6);
        EXPECT_NEAR(Calibration::VernierHandleScale(30.0, true), 36.0 / 96.0, 1e-6);
        EXPECT_NEAR(Calibration::VernierHandleScale(30.0, false), 0.0, 1e-6);
        EXPECT_NEAR(Calibration::VernierHandleScale(0.0, true), 0.0, 1e-6);
    }

    // 20. smartMonitorId JSON 编解码（含归一化与旧版无该字段向后兼容）& rememberedDisplayOrigins 持久化
    void TestSmartMonitorIdAndRememberedOriginsCodec()
    {
        // 1) PeerDisplayDescriptor smartMonitorId 归一化与往返
        PeerProtocol::PeerDisplayDescriptor desc{};
        desc.displayKey = "win-xmi-1";
        desc.name = "Redmi G Pro 27U";
        desc.pnpId = "XMI27B3";
        desc.serialNumber = 0;
        desc.isSmartMonitor = true;
        desc.smartMonitorId = "ea46-c887";
        desc.refreshRateHz = 160;

        auto descJson = PeerProtocol::Json::Stringify(PeerProtocol::ToJson(desc));
        EXPECT_TRUE(descJson.find("\"smartMonitorId\":\"EA46C887\"") != std::string::npos);
        EXPECT_TRUE(descJson.find("\"refreshRateHz\":160") != std::string::npos);
        auto parsedDesc = PeerProtocol::ParsePeerDisplayDescriptor(*PeerProtocol::Json::Parse(descJson));
        EXPECT_TRUE(parsedDesc.has_value());
        EXPECT_EQ(parsedDesc->smartMonitorId, std::string("EA46C887"));
        EXPECT_EQ(parsedDesc->refreshRateHz, 160);

        // 空 smartMonitorId / 0 refreshRateHz 不得写入 JSON，旧版缺失该字段解析为默认值
        PeerProtocol::PeerDisplayDescriptor plainDesc{};
        plainDesc.displayKey = "win-plain";
        plainDesc.name = "Generic";
        auto plainJson = PeerProtocol::Json::Stringify(PeerProtocol::ToJson(plainDesc));
        EXPECT_TRUE(plainJson.find("smartMonitorId") == std::string::npos);
        EXPECT_TRUE(plainJson.find("refreshRateHz") == std::string::npos);
        auto parsedPlain = PeerProtocol::ParsePeerDisplayDescriptor(*PeerProtocol::Json::Parse(plainJson));
        EXPECT_TRUE(parsedPlain.has_value());
        EXPECT_EQ(parsedPlain->smartMonitorId, std::string(""));
        EXPECT_EQ(parsedPlain->refreshRateHz, 0);

        // 2) UnifiedDisplayPlacement smartMonitorId 归一化与往返
        PeerProtocol::UnifiedDisplayPlacement pl{};
        pl.hostId = "win-1";
        pl.hostOs = "windows";
        pl.displayKey = "win-xmi-1";
        pl.pnpId = "XMI27B3";
        pl.serialNumber = 0;
        pl.smartMonitorId = " 1122:33aa ";
        auto plJson = PeerProtocol::Json::Stringify(PeerProtocol::ToJson(pl));
        EXPECT_TRUE(plJson.find("\"smartMonitorId\":\"112233AA\"") != std::string::npos);
        auto parsedPl = PeerProtocol::ParseUnifiedDisplayPlacement(*PeerProtocol::Json::Parse(plJson));
        EXPECT_TRUE(parsedPl.has_value());
        EXPECT_EQ(parsedPl->smartMonitorId, std::string("112233AA"));

        // 旧版 UnifiedDisplayPlacement JSON（无 smartMonitorId）
        std::string legacyPlJson = R"({"hostId":"mac-1","hostOs":"macos","displayKey":"mac-1","pnpId":"XMI27B3","serialNumber":0,"name":"Redmi"})";
        auto parsedLegacyPl = PeerProtocol::ParseUnifiedDisplayPlacement(*PeerProtocol::Json::Parse(legacyPlJson));
        EXPECT_TRUE(parsedLegacyPl.has_value());
        EXPECT_EQ(parsedLegacyPl->smartMonitorId, std::string(""));

        // 3) PeerLinkConfig rememberedDisplayOrigins 往返（含 updatedAtMs/widthMm/heightMm 与旧版缺省字段兼容）
        PeerProtocol::PeerLinkConfig cfg{};
        cfg.localHostId = "win-1";
        cfg.rememberedDisplayOrigins["win-1#win-portrait"] = PeerProtocol::UnifiedDisplayOriginMm{ -336.0, 20.5, 200000, 336.0, 597.0 };
        cfg.rememberedDisplayOrigins["mac-1#mac-main"] = PeerProtocol::UnifiedDisplayOriginMm{ 0.0, 0.0 };
        auto cfgJson = PeerProtocol::SerializePeerLinkConfig(cfg);
        EXPECT_TRUE(cfgJson.find("\"updatedAtMs\":200000") != std::string::npos);
        EXPECT_TRUE(cfgJson.find("\"widthMm\":336") != std::string::npos);
        EXPECT_TRUE(cfgJson.find("\"heightMm\":597") != std::string::npos);
        auto parsedCfg = PeerProtocol::ParsePeerLinkConfig(cfgJson);
        EXPECT_TRUE(parsedCfg.has_value());
        EXPECT_EQ(parsedCfg->rememberedDisplayOrigins.size(), size_t(2));
        EXPECT_NEAR(parsedCfg->rememberedDisplayOrigins.at("win-1#win-portrait").xMm, -336.0, 0.01);
        EXPECT_NEAR(parsedCfg->rememberedDisplayOrigins.at("win-1#win-portrait").yMm, 20.5, 0.01);
        EXPECT_EQ(parsedCfg->rememberedDisplayOrigins.at("win-1#win-portrait").updatedAtMs, int64_t(200000));
        EXPECT_NEAR(parsedCfg->rememberedDisplayOrigins.at("win-1#win-portrait").widthMm, 336.0, 0.01);
        EXPECT_NEAR(parsedCfg->rememberedDisplayOrigins.at("win-1#win-portrait").heightMm, 597.0, 0.01);
        EXPECT_EQ(parsedCfg->rememberedDisplayOrigins.at("mac-1#mac-main").updatedAtMs, int64_t(0));
        EXPECT_NEAR(parsedCfg->rememberedDisplayOrigins.at("mac-1#mac-main").widthMm, 0.0, 0.01);
        EXPECT_NEAR(parsedCfg->rememberedDisplayOrigins.at("mac-1#mac-main").heightMm, 0.0, 0.01);

        // 旧版 rememberedDisplayOrigins 条目（无 updatedAtMs/widthMm/heightMm）向后兼容
        auto legacyOriginCfg = PeerProtocol::ParsePeerLinkConfig(
            R"({"v":2,"localHostId":"win-1","rememberedDisplayOrigins":{"win-1#win-old":{"xMm":-594.3,"yMm":495.2}}})");
        EXPECT_TRUE(legacyOriginCfg.has_value());
        EXPECT_EQ(legacyOriginCfg->rememberedDisplayOrigins.size(), size_t(1));
        EXPECT_NEAR(legacyOriginCfg->rememberedDisplayOrigins.at("win-1#win-old").xMm, -594.3, 0.01);
        EXPECT_EQ(legacyOriginCfg->rememberedDisplayOrigins.at("win-1#win-old").updatedAtMs, int64_t(0));
        EXPECT_NEAR(legacyOriginCfg->rememberedDisplayOrigins.at("win-1#win-old").widthMm, 0.0, 0.01);
        EXPECT_NEAR(legacyOriginCfg->rememberedDisplayOrigins.at("win-1#win-old").heightMm, 0.0, 0.01);

        // 旧版 PeerLinkConfig JSON（无 rememberedDisplayOrigins）向后兼容
        auto legacyCfg = PeerProtocol::ParsePeerLinkConfig(R"({"v":2,"localHostId":"win-1"})");
        EXPECT_TRUE(legacyCfg.has_value());
        EXPECT_TRUE(legacyCfg->rememberedDisplayOrigins.empty());
    }

    // 21. Windows 0 活跃屏（防无头保活 isActive=false）彻底裁剪幽灵屏 + XMI27B3 serial 0 按 smartMonitorId 精准去重 + rememberedOrigins 恢复
    void TestPhantomDisplayPruningSmartIdDedupAndRememberedOrigins()
    {
        auto makeDesc = [](
            std::string key,
            std::string pnp,
            uint32_t serial,
            std::string smartId,
            double bx, double by, double bw, double bh,
            double wMm, double hMm,
            bool active, bool primary, int rot = 0) {
            PeerProtocol::PeerDisplayDescriptor d{};
            d.displayKey = std::move(key);
            d.name = d.displayKey;
            d.pnpId = std::move(pnp);
            d.serialNumber = serial;
            d.smartMonitorId = std::move(smartId);
            d.isSmartMonitor = !d.smartMonitorId.empty();
            d.boundsX = bx;
            d.boundsY = by;
            d.boundsW = bw;
            d.boundsH = bh;
            d.pixelWidth = static_cast<int>(bw);
            d.pixelHeight = static_cast<int>(bh);
            d.orientedWidthMm = wMm;
            d.orientedHeightMm = hMm;
            d.isActive = active;
            d.isPrimary = primary;
            d.rotationDegrees = rot;
            return d;
        };

        // ---- 场景 A：本机（Windows）activeDisplayCount == 0（竖屏被防无头保活但 isActive == false）+ 对端（Mac）3 屏活跃 ----
        PeerProtocol::PeerHostTopology winZeroActive{};
        winZeroActive.hostId = "win-host";
        winZeroActive.hostName = "WinPC";
        winZeroActive.os = "windows";
        winZeroActive.activeDisplayCount = 0;
        winZeroActive.displays = {
            makeDesc("win-portrait", "XMI27B3", 0, "EA46C887", 0, 0, 2160, 3840, 336.0, 597.0, /*active=*/false, true, 90),
        };

        PeerProtocol::PeerHostTopology macThreeActive{};
        macThreeActive.hostId = "mac-host";
        macThreeActive.hostName = "MacBook";
        macThreeActive.os = "macos";
        macThreeActive.activeDisplayCount = 3;
        macThreeActive.displays = {
            makeDesc("mac-builtin", "APP0001", 1001, "", 0, 0, 1512, 982, 302.0, 196.0, true, true),
            makeDesc("mac-ext-1", "XMI27B3", 0, "11223344", 1512, 0, 2560, 1440, 597.0, 336.0, true, false),
            makeDesc("mac-ext-2", "XMI27B3", 0, "EA46C887", 4072, 0, 1440, 2560, 336.0, 597.0, true, false, 90),
        };

        // 已有旧布局中还残留着 win-portrait 在左侧 (-336, 0)
        PeerProtocol::UnifiedWorkspaceLayout existingWithWin{};
        existingWithWin.updatedAtMs = 1000;
        existingWithWin.displays = {
            PeerLayout::UnifiedDetail::MakePlacementFromDescriptor(winZeroActive, winZeroActive.displays[0], -336.0, 15.0),
            PeerLayout::UnifiedDetail::MakePlacementFromDescriptor(macThreeActive, macThreeActive.displays[0], 0.0, 0.0),
            PeerLayout::UnifiedDetail::MakePlacementFromDescriptor(macThreeActive, macThreeActive.displays[1], 302.0, 0.0),
            PeerLayout::UnifiedDetail::MakePlacementFromDescriptor(macThreeActive, macThreeActive.displays[2], 899.0, 0.0),
        };

        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> remembered;
        PeerProtocol::RecordRememberedDisplayOrigins(remembered, existingWithWin);

        auto pruned = PeerLayout::SynthesizeOrMergeUnifiedLayout(
            existingWithWin, winZeroActive, macThreeActive, 2000, false, &remembered);
        EXPECT_EQ(pruned.displays.size(), size_t(3));
        for (auto const& p : pruned.displays)
        {
            EXPECT_EQ(p.hostId, std::string("mac-host"));
        }

        // ---- 场景 B：SamePhysicalMonitor 针对 serialNumber == 0 的双 XMI27B3 通过 smartMonitorId 精准去重 ----
        EXPECT_TRUE(PeerLayout::UnifiedDetail::SamePhysicalMonitor("ea46-c887", "XMI27B3", 0, "EA46C887", "XMI27B3", 0));
        EXPECT_TRUE(!PeerLayout::UnifiedDetail::SamePhysicalMonitor("EA46C887", "XMI27B3", 0, "11223344", "XMI27B3", 0));
        // 若某侧无 smartMonitorId 且 serial == 0，不误判为同屏；有合法非零 serial + 同 pnpId 仍回退匹配
        EXPECT_TRUE(!PeerLayout::UnifiedDetail::SamePhysicalMonitor("", "XMI27B3", 0, "EA46C887", "XMI27B3", 0));
        EXPECT_TRUE(PeerLayout::UnifiedDetail::SamePhysicalMonitor("", "DEL4001", 98765, "", "DEL4001", 98765));

        // Windows 活跃着 EA46C887，Mac 拓扑中同时含 11223344 和 EA46C887（假设瞬态重复上报）：
        // 仅去重 EA46C887，绝不误删另一台同型号 XMI27B3 (11223344)！
        PeerProtocol::PeerHostTopology winOneActive = winZeroActive;
        winOneActive.activeDisplayCount = 1;
        winOneActive.displays[0].isActive = true;

        auto deduped = PeerLayout::SynthesizeOrMergeUnifiedLayout(
            pruned, winOneActive, macThreeActive, 3000, false, &remembered);
        // 应包含: win-portrait (EA46C887) + mac-builtin + mac-ext-1 (11223344) = 3 块屏（mac-ext-2 EA46C887 被去重）
        EXPECT_EQ(deduped.displays.size(), size_t(3));
        bool foundWinPortrait = false;
        bool foundMacExt1 = false;
        bool foundMacExt2 = false;
        double restoredWinX = 0.0;
        double restoredWinY = 0.0;
        for (auto const& p : deduped.displays)
        {
            if (p.hostId == "win-host" && p.displayKey == "win-portrait")
            {
                foundWinPortrait = true;
                restoredWinX = p.xMm;
                restoredWinY = p.yMm;
            }
            if (p.hostId == "mac-host" && p.displayKey == "mac-ext-1") foundMacExt1 = true;
            if (p.hostId == "mac-host" && p.displayKey == "mac-ext-2") foundMacExt2 = true;
        }
        EXPECT_TRUE(foundWinPortrait);
        EXPECT_TRUE(foundMacExt1);
        EXPECT_TRUE(!foundMacExt2);

        // ---- 场景 C：rememberedOrigins 恢复验证（Windows 竖屏从 0 屏切回 1 屏恢复至历史 (-336, 15)）----
        EXPECT_NEAR(restoredWinX, -336.0, 0.1);
        EXPECT_NEAR(restoredWinY, 15.0, 0.1);

        // 对称验证（Mac 作为 local，Windows 作为 peer 从 0 屏恢复 1 屏，同样恢复至 (-336, 15) 而非落到最右侧）
        PeerProtocol::PeerHostTopology macTwoActive = macThreeActive;
        macTwoActive.activeDisplayCount = 2;
        macTwoActive.displays.pop_back(); // mac-ext-2 已切回 Windows

        auto peerRestored = PeerLayout::SynthesizeOrMergeUnifiedLayout(
            pruned, macTwoActive, winOneActive, 4000, false, &remembered);
        EXPECT_EQ(peerRestored.displays.size(), size_t(3));
        bool foundPeerWin = false;
        for (auto const& p : peerRestored.displays)
        {
            if (p.hostId == "win-host" && p.displayKey == "win-portrait")
            {
                foundPeerWin = true;
                EXPECT_NEAR(p.xMm, -336.0, 0.1);
                EXPECT_NEAR(p.yMm, 15.0, 0.1);
            }
        }
        EXPECT_TRUE(foundPeerWin);
    }

    // 23. refreshLocalPositionsFromOs == false 保护既有对端校准坐标不被本机新增/回归屏推离，
    //     并验证三屏基准（竖屏 Win + 横屏 Mac + 内屏 Mac）在瞬态重连/软断开往返后相对坐标与接缝完全不变
    void TestOffHostLayoutGuardPreservesCalibratedPeerAndThreeScreenRoundTrip()
    {
        auto makeDesc = [](
            std::string key, std::string pnp, uint32_t serial, std::string smartId,
            double bx, double by, double bw, double bh, double wMm, double hMm,
            bool active, bool primary, bool builtin, int rot = 0) {
            PeerProtocol::PeerDisplayDescriptor d{};
            d.displayKey = std::move(key);
            d.name = d.displayKey;
            d.pnpId = std::move(pnp);
            d.serialNumber = serial;
            d.smartMonitorId = std::move(smartId);
            d.boundsX = bx; d.boundsY = by; d.boundsW = bw; d.boundsH = bh;
            d.pixelWidth = static_cast<int>(bw);
            d.pixelHeight = static_cast<int>(bh);
            d.orientedWidthMm = wMm;
            d.orientedHeightMm = hMm;
            d.isActive = active;
            d.isPrimary = primary;
            d.isBuiltin = builtin;
            d.isSmartMonitor = !d.smartMonitorId.empty();
            d.rotationDegrees = rot;
            return d;
        };

        auto findDisp = [](PeerProtocol::UnifiedWorkspaceLayout const& layout,
                           std::string const& hostId,
                           std::string const& key) -> PeerProtocol::UnifiedDisplayPlacement const* {
            for (auto const& d : layout.displays)
            {
                if (d.hostId == hostId && d.displayKey == key) return &d;
            }
            return nullptr;
        };

        // ---- 场景 A：refreshLocalPositionsFromOs = false 时，本机新增/回归屏与已校准对端屏重叠，绝不推离对端既有校准坐标 ----
        {
            PeerProtocol::PeerHostTopology winTwo{};
            winTwo.hostId = "win-host";
            winTwo.hostName = "WinPC";
            winTwo.os = "windows";
            winTwo.activeDisplayCount = 2;
            winTwo.displays = {
                makeDesc("win-portrait", "XMI27B3", 0, "AAAAAAAA", 0, 0, 2160, 3840, 336.0, 597.0, true, true, false, 90),
                // OS 排布把回归的 win-extra 紧贴在 win-portrait 右侧，恰好与已校准的 mac-ext 重叠！
                makeDesc("win-extra", "DEL4001", 7777, "", 2160, 400, 3840, 2160, 597.0, 336.0, true, false, false, 0),
            };

            PeerProtocol::PeerHostTopology macOne{};
            macOne.hostId = "mac-host";
            macOne.hostName = "MacBook";
            macOne.os = "macos";
            macOne.activeDisplayCount = 1;
            macOne.displays = {
                makeDesc("mac-ext", "APP9001", 8888, "", 0, 0, 2560, 1440, 597.0, 336.0, true, true, false, 0),
            };

            PeerProtocol::UnifiedWorkspaceLayout calibrated{};
            calibrated.v = PeerProtocol::kProtocolVersion;
            calibrated.updatedAtMs = 1000;
            calibrated.updatedByHostId = "win-host";
            calibrated.displays = {
                PeerLayout::UnifiedDetail::MakePlacementFromDescriptor(winTwo, winTwo.displays[0], 0.0, 0.0),
                PeerLayout::UnifiedDetail::MakePlacementFromDescriptor(macOne, macOne.displays[0], 336.0, 112.5),
            };

            auto merged = PeerLayout::SynthesizeOrMergeUnifiedLayout(
                calibrated, winTwo, macOne, 2000, /*refreshLocalPositionsFromOs=*/false);
            EXPECT_EQ(merged.displays.size(), size_t(3));
            auto const* winP = findDisp(merged, "win-host", "win-portrait");
            auto const* winExtra = findDisp(merged, "win-host", "win-extra");
            auto const* macExt = findDisp(merged, "mac-host", "mac-ext");
            EXPECT_TRUE(winP != nullptr && winExtra != nullptr && macExt != nullptr);
            // 既有本地存活屏与既有对端校准屏坐标 100% 保持不动
            EXPECT_NEAR(winP->xMm, 0.0, 0.05);
            EXPECT_NEAR(winP->yMm, 0.0, 0.05);
            EXPECT_NEAR(macExt->xMm, 336.0, 0.05);
            EXPECT_NEAR(macExt->yMm, 112.5, 0.05);
            // 新增/回归本机屏不得与对端校准屏或本机存活屏重叠 > 1mm
            EXPECT_TRUE(!PeerLayout::UnifiedDetail::RectsOverlapByMoreThan(*winExtra, *macExt, 1.0));
            EXPECT_TRUE(!PeerLayout::UnifiedDetail::RectsOverlapByMoreThan(*winExtra, *winP, 1.0));
        }

        // ---- 场景 B：三屏基准（竖屏 Win + 横屏 Mac + 内屏 Mac）瞬态重连/软断开往返后相对坐标与接缝完全不变 ----
        {
            PeerProtocol::PeerHostTopology winPortraitOnly{};
            winPortraitOnly.hostId = "win-host";
            winPortraitOnly.hostName = "WinPC";
            winPortraitOnly.os = "windows";
            winPortraitOnly.activeDisplayCount = 1;
            winPortraitOnly.displays = {
                makeDesc("win-portrait", "XMI27B3", 0, "AA11BB22", 0, 0, 2160, 3840, 336.0, 597.0, true, true, false, 90),
            };

            PeerProtocol::PeerHostTopology macTwo{};
            macTwo.hostId = "mac-host";
            macTwo.hostName = "MacBook";
            macTwo.os = "macos";
            macTwo.activeDisplayCount = 2;
            macTwo.displays = {
                // Mac 横屏（共享智能屏 CC33DD44）位于 Mac 内屏左侧
                makeDesc("mac-landscape", "XMI27B3", 0, "CC33DD44", -2560, -458, 2560, 1440, 597.0, 336.0, true, false, false, 0),
                makeDesc("mac-builtin", "APP0001", 1001, "", 0, 0, 1512, 982, 302.0, 196.0, true, true, true, 0),
            };

            // 初始校准 3 屏基准：Win 竖屏 (0, 0) | Mac 横屏 (336.0, 130.0) | Mac 内屏 (933.0, ...)
            // 先按 ConvertHostTopologyToMmPlacements 获取 Mac 两屏精确相对偏移（按 displayKey 查找，不依赖返回顺序）
            auto macMm = PeerLayout::ConvertHostTopologyToMmPlacements(macTwo, 0.0, 0.0);
            PeerProtocol::UnifiedDisplayPlacement const* mmLand = nullptr;
            PeerProtocol::UnifiedDisplayPlacement const* mmBuilt = nullptr;
            for (auto const& m : macMm)
            {
                if (m.displayKey == "mac-landscape") mmLand = &m;
                if (m.displayKey == "mac-builtin") mmBuilt = &m;
            }
            EXPECT_TRUE(mmLand != nullptr && mmBuilt != nullptr);
            double const macShiftX = 336.0 - mmLand->xMm;
            double const macShiftY = 130.0 - mmLand->yMm;
            double const baseMacLandX = mmLand->xMm + macShiftX;
            double const baseMacLandY = mmLand->yMm + macShiftY;
            double const baseMacBuiltX = mmBuilt->xMm + macShiftX;
            double const baseMacBuiltY = mmBuilt->yMm + macShiftY;

            PeerProtocol::UnifiedWorkspaceLayout baseline{};
            baseline.v = PeerProtocol::kProtocolVersion;
            baseline.updatedAtMs = 1000;
            baseline.updatedByHostId = "win-host";
            baseline.displays = {
                PeerLayout::UnifiedDetail::MakePlacementFromDescriptor(winPortraitOnly, winPortraitOnly.displays[0], 0.0, 0.0),
                PeerLayout::UnifiedDetail::MakePlacementFromDescriptor(macTwo, macTwo.displays[0], baseMacLandX, baseMacLandY),
                PeerLayout::UnifiedDetail::MakePlacementFromDescriptor(macTwo, macTwo.displays[1], baseMacBuiltX, baseMacBuiltY),
            };

            std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> remembered;
            PeerProtocol::RecordRememberedDisplayOrigins(remembered, baseline);

            auto const seamsBefore = PeerLayout::ResolveAllWorkspaceSeams(baseline, winPortraitOnly, macTwo);
            EXPECT_TRUE(seamsBefore.seams.size() >= 2u);

            // 瞬态重连：Windows 暂时把共享横屏 CC33DD44 接回（甚至 OS 尺寸略微多 10mm 与 mac-builtin 重叠），
            // 用 refreshLocalPositionsFromOs = false 合并时，mac-landscape 被 smartMonitorId 去重，mac-builtin 绝不被推飞！
            PeerProtocol::PeerHostTopology winTransientReconnect = winPortraitOnly;
            winTransientReconnect.activeDisplayCount = 2;
            winTransientReconnect.displays.push_back(
                makeDesc("win-landscape", "XMI27B3", 0, "CC33DD44", 2160, 800, 3840, 2160, 610.0, 340.0, true, false, false, 0));

            auto duringTransient = PeerLayout::SynthesizeOrMergeUnifiedLayout(
                baseline, winTransientReconnect, macTwo, 2000, /*refreshLocalPositionsFromOs=*/false, &remembered);
            EXPECT_EQ(duringTransient.displays.size(), size_t(3));
            EXPECT_TRUE(findDisp(duringTransient, "mac-host", "mac-landscape") == nullptr); // smartMonitorId 去重
            auto const* macBuiltDuring = findDisp(duringTransient, "mac-host", "mac-builtin");
            auto const* winPortDuring = findDisp(duringTransient, "win-host", "win-portrait");
            EXPECT_TRUE(macBuiltDuring != nullptr && winPortDuring != nullptr);
            EXPECT_NEAR(winPortDuring->xMm, 0.0, 0.1);
            EXPECT_NEAR(winPortDuring->yMm, 0.0, 0.1);
            EXPECT_NEAR(macBuiltDuring->xMm, baseMacBuiltX, 0.1);
            EXPECT_NEAR(macBuiltDuring->yMm, baseMacBuiltY, 0.1);

            // 再次软断开恢复：Windows 回到仅 win-portrait，Mac 保持 [mac-landscape, mac-builtin]
            auto afterRoundTrip = PeerLayout::SynthesizeOrMergeUnifiedLayout(
                duringTransient, winPortraitOnly, macTwo, 3000, /*refreshLocalPositionsFromOs=*/false, &remembered);
            EXPECT_EQ(afterRoundTrip.displays.size(), size_t(3));
            auto const* winPortAfter = findDisp(afterRoundTrip, "win-host", "win-portrait");
            auto const* macLandAfter = findDisp(afterRoundTrip, "mac-host", "mac-landscape");
            auto const* macBuiltAfter = findDisp(afterRoundTrip, "mac-host", "mac-builtin");
            EXPECT_TRUE(winPortAfter != nullptr && macLandAfter != nullptr && macBuiltAfter != nullptr);
            EXPECT_NEAR(winPortAfter->xMm, 0.0, 0.1);
            EXPECT_NEAR(winPortAfter->yMm, 0.0, 0.1);
            EXPECT_NEAR(macLandAfter->xMm, baseMacLandX, 0.1);
            EXPECT_NEAR(macLandAfter->yMm, baseMacLandY, 0.1);
            EXPECT_NEAR(macBuiltAfter->xMm, baseMacBuiltX, 0.1);
            EXPECT_NEAR(macBuiltAfter->yMm, baseMacBuiltY, 0.1);

            auto const seamsAfter = PeerLayout::ResolveAllWorkspaceSeams(afterRoundTrip, winPortraitOnly, macTwo);
            EXPECT_EQ(seamsAfter.seams.size(), seamsBefore.seams.size());
            for (size_t i = 0; i < seamsBefore.seams.size(); ++i)
            {
                auto const& sb = seamsBefore.seams[i];
                auto const& sa = seamsAfter.seams[i];
                EXPECT_EQ(sa.seamId, sb.seamId);
                EXPECT_TRUE(sa.kind == sb.kind && sa.axis == sb.axis);
                EXPECT_NEAR(sa.overlapStartMm, sb.overlapStartMm, 0.15);
                EXPECT_NEAR(sa.overlapEndMm, sb.overlapEndMm, 0.15);
                EXPECT_NEAR(sa.offsetMm, sb.offsetMm, 0.15);
            }
        }
    }

    // 24. P0 v2.8.0: 双路径解绑保留本机校准、画布元数据回填、同构画布光缝分类、0mm HiDPI 修正与 16 屏容量
    void TestUnpairPreservesLocalCalibrationHomogeneousSeamsAndHidpiFallback()
    {
        // A. StripRemotePeerDisplaysOnUnpair: 保留本机多屏精确 mm 校准坐标 + 仅清理远端 rememberedOrigins
        {
            PeerProtocol::UnifiedWorkspaceLayout existing{};
            existing.v = PeerProtocol::kProtocolVersion;
            existing.updatedAtMs = 10000;
            existing.updatedByHostId = "win-local";

            PeerProtocol::UnifiedDisplayPlacement loc1{};
            loc1.hostId = "win-local";
            loc1.hostOs = "windows";
            loc1.hostName = "Desk-Win";
            loc1.displayKey = "win-disp-1";
            loc1.smartMonitorId = "AA11BB22";
            loc1.widthMm = 597.0; loc1.heightMm = 336.0;
            loc1.xMm = 12.5; loc1.yMm = -44.2;

            PeerProtocol::UnifiedDisplayPlacement loc2{};
            loc2.hostId = "win-local";
            loc2.hostOs = "windows";
            loc2.hostName = "Desk-Win";
            loc2.displayKey = "win-disp-2";
            loc2.widthMm = 336.0; loc2.heightMm = 597.0;
            loc2.xMm = 609.5; loc2.yMm = -180.7;

            PeerProtocol::UnifiedDisplayPlacement rem1{};
            rem1.hostId = "win-peer";
            rem1.hostOs = "windows";
            rem1.hostName = "Laptop-Win";
            rem1.displayKey = "peer-disp-1";
            rem1.widthMm = 344.0; rem1.heightMm = 215.0;
            rem1.xMm = -331.5; rem1.yMm = 30.0;

            existing.displays = { loc1, loc2, rem1 };

            std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> remembered{
                { "win-local#win-disp-1", { 12.5, -44.2 } },
                { "win-local#win-disp-2", { 609.5, -180.7 } },
                { "win-local#win-offline-3", { -597.0, 0.0 } },
                { "win-peer#peer-disp-1", { -331.5, 30.0 } },
                { "old-mac#mac-1", { 999.0, 10.0 } },
            };

            auto stripped = PeerLayout::StripRemotePeerDisplaysOnUnpair(
                existing, "win-local", remembered, 20000);
            EXPECT_TRUE(stripped.has_value());
            EXPECT_EQ(stripped->updatedAtMs, 20000);
            EXPECT_EQ(stripped->updatedByHostId, "win-local");
            EXPECT_EQ(stripped->displays.size(), size_t(2));
            EXPECT_EQ(stripped->displays[0].displayKey, "win-disp-1");
            EXPECT_NEAR(stripped->displays[0].xMm, 12.5, 1e-6);
            EXPECT_NEAR(stripped->displays[0].yMm, -44.2, 1e-6);
            EXPECT_NEAR(stripped->displays[0].widthMm, 597.0, 1e-6);
            EXPECT_EQ(stripped->displays[0].smartMonitorId, "AA11BB22");
            EXPECT_EQ(stripped->displays[1].displayKey, "win-disp-2");
            EXPECT_NEAR(stripped->displays[1].xMm, 609.5, 1e-6);
            EXPECT_NEAR(stripped->displays[1].yMm, -180.7, 1e-6);

            // rememberedOrigins 清理了全部远端键，100% 保留本机活跃与离线记忆原点
            EXPECT_EQ(remembered.size(), size_t(3));
            EXPECT_TRUE(remembered.find("win-local#win-disp-1") != remembered.end());
            EXPECT_TRUE(remembered.find("win-local#win-disp-2") != remembered.end());
            EXPECT_TRUE(remembered.find("win-local#win-offline-3") != remembered.end());
            EXPECT_TRUE(remembered.find("win-peer#peer-disp-1") == remembered.end());
            EXPECT_TRUE(remembered.find("old-mac#mac-1") == remembered.end());

            // existing == std::nullopt 时返回 nullopt 且仍清理远端键
            remembered["ghost-peer#g1"] = { 1.0, 2.0 };
            auto emptyStrip = PeerLayout::StripRemotePeerDisplaysOnUnpair(
                std::nullopt, "win-local", remembered, 21000);
            EXPECT_TRUE(!emptyStrip.has_value());
            EXPECT_TRUE(remembered.find("ghost-peer#g1") == remembered.end());
            EXPECT_TRUE(remembered.find("win-local#win-disp-1") != remembered.end());

            // B. BackfillDisplayMetadataFromExisting: 画布提交（无 smartMonitorId）回填保留 smartMonitorId
            std::vector<PeerProtocol::UnifiedDisplayPlacement> canvasEdited = stripped->displays;
            canvasEdited[0].smartMonitorId.clear();
            canvasEdited[0].xMm = 50.0;
            canvasEdited[0].yMm = -10.0;
            PeerLayout::BackfillDisplayMetadataFromExisting(canvasEdited, existing);
            EXPECT_EQ(canvasEdited[0].smartMonitorId, "AA11BB22");
            EXPECT_NEAR(canvasEdited[0].xMm, 50.0, 1e-6);
            EXPECT_NEAR(canvasEdited[0].yMm, -10.0, 1e-6);
        }

        // C. ClassifyCanvasSeamKind: 同构 Win↔Win 与同机接缝判定（绝不依赖 hostOs）
        {
            EXPECT_TRUE(PeerLayout::ClassifyCanvasSeamKind("win-a", true, "win-b", false)
                == PeerLayout::CanvasSeamKind::CrossHost);
            EXPECT_TRUE(PeerLayout::ClassifyCanvasSeamKind("win-a", true, "win-a", true)
                == PeerLayout::CanvasSeamKind::IntraHost);
            EXPECT_TRUE(PeerLayout::ClassifyCanvasSeamKind("mac-1", false, "mac-2", false)
                == PeerLayout::CanvasSeamKind::CrossHost);
            // hostId 为空时回退 isLocalA != isLocalB
            EXPECT_TRUE(PeerLayout::ClassifyCanvasSeamKind("", true, "", false)
                == PeerLayout::CanvasSeamKind::CrossHost);
            EXPECT_TRUE(PeerLayout::ClassifyCanvasSeamKind("", true, "", true)
                == PeerLayout::CanvasSeamKind::IntraHost);
            EXPECT_TRUE(PeerLayout::ClassifyCanvasSeamKind("win-a", true, "", false)
                == PeerLayout::CanvasSeamKind::CrossHost);
        }

        // D. SafeMmExtent HiDPI 修正 & 2 参数旧签名兼容
        {
            // 有真实 EDID mm 时原样返回
            EXPECT_NEAR(PeerLayout::SafeMmExtent(597.0, 3840.0, 2.0), 597.0, 1e-6);
            // 旧双参数默认 dpiScale=1.0 兼容
            EXPECT_NEAR(PeerLayout::SafeMmExtent(0.0, 1920.0), 508.0, 0.05);
            // 4K 150% 无 EDID: 3840 / (96 * 1.5) * 25.4 ≈ 677.33mm（而非 1016mm 40 寸巨屏）
            EXPECT_NEAR(PeerLayout::SafeMmExtent(0.0, 3840.0, 1.5), 677.333, 0.1);
            // 4K 200% 无 EDID: 3840 / (96 * 2.0) * 25.4 = 508.0mm
            EXPECT_NEAR(PeerLayout::SafeMmExtent(0.0, 3840.0, 2.0), 508.0, 0.05);
            // 非法 dpiScale (<= 1.0) 安全钳位为 1.0
            EXPECT_NEAR(PeerLayout::SafeMmExtent(0.0, 1920.0, 0.0), 508.0, 0.05);

            // Windows 4K 150% (boundsW==pixelWidth==3840, scaleFactor=1.5, orientedWidthMm=0)
            PeerProtocol::PeerHostTopology winTopo{};
            winTopo.hostId = "win-hidpi"; winTopo.os = "windows";
            PeerProtocol::PeerDisplayDescriptor win4k{};
            win4k.displayKey = "w4k"; win4k.isActive = true; win4k.isPrimary = true;
            win4k.boundsW = 3840.0; win4k.boundsH = 2160.0;
            win4k.pixelWidth = 3840; win4k.pixelHeight = 2160;
            win4k.scaleFactor = 1.5;
            win4k.orientedWidthMm = 0.0; win4k.orientedHeightMm = 0.0;
            auto winPlace = PeerLayout::UnifiedDetail::MakePlacementFromDescriptor(winTopo, win4k, 0.0, 0.0);
            EXPECT_NEAR(winPlace.widthMm, 677.333, 0.1);
            EXPECT_NEAR(winPlace.heightMm, 381.0, 0.1);

            // macOS 5K Retina 2x (boundsW=2560 点坐标, pixelWidth=5120, scaleFactor=2.0, orientedWidthMm=0) 不重复除
            PeerProtocol::PeerHostTopology macTopo{};
            macTopo.hostId = "mac-hidpi"; macTopo.os = "macos";
            PeerProtocol::PeerDisplayDescriptor mac5k{};
            mac5k.displayKey = "m5k"; mac5k.isActive = true; mac5k.isPrimary = true;
            mac5k.boundsW = 2560.0; mac5k.boundsH = 1440.0;
            mac5k.pixelWidth = 5120; mac5k.pixelHeight = 2880;
            mac5k.scaleFactor = 2.0;
            mac5k.orientedWidthMm = 0.0; mac5k.orientedHeightMm = 0.0;
            auto macPlace = PeerLayout::UnifiedDetail::MakePlacementFromDescriptor(macTopo, mac5k, 0.0, 0.0);
            EXPECT_NEAR(macPlace.widthMm, 677.333, 0.1);
            EXPECT_NEAR(macPlace.heightMm, 381.0, 0.1);
        }

        // E. TrayProtocol 容量扩容至 8 / 16
        {
            EXPECT_EQ(TrayProtocol::MaxPeerRemoteDisplays, 8);
            EXPECT_EQ(TrayProtocol::MaxUnifiedDisplays, 16);
        }
    }

    // 25. PeerSmartPortClaim 线协议契约：往返/归一化/排序去重/非法值过滤/旧版兼容/合成 HostId 非冲突性
    void TestPeerSmartPortClaimsContract()
    {
        // A. NormalizePortClaimHostOs
        EXPECT_EQ(PeerProtocol::NormalizePortClaimHostOs("mac"), std::string("mac"));
        EXPECT_EQ(PeerProtocol::NormalizePortClaimHostOs("MAC"), std::string("mac"));
        EXPECT_EQ(PeerProtocol::NormalizePortClaimHostOs("MacOS"), std::string("mac"));
        EXPECT_EQ(PeerProtocol::NormalizePortClaimHostOs("  macos  "), std::string("mac"));
        EXPECT_EQ(PeerProtocol::NormalizePortClaimHostOs("win"), std::string("win"));
        EXPECT_EQ(PeerProtocol::NormalizePortClaimHostOs("Windows"), std::string("win"));
        EXPECT_EQ(PeerProtocol::NormalizePortClaimHostOs("WIN"), std::string("win"));
        EXPECT_EQ(PeerProtocol::NormalizePortClaimHostOs("linux"), std::string(""));
        EXPECT_EQ(PeerProtocol::NormalizePortClaimHostOs("darwin"), std::string(""));
        EXPECT_EQ(PeerProtocol::NormalizePortClaimHostOs("osx"), std::string(""));
        EXPECT_EQ(PeerProtocol::NormalizePortClaimHostOs("win32"), std::string(""));
        EXPECT_EQ(PeerProtocol::NormalizePortClaimHostOs("win64"), std::string(""));
        EXPECT_EQ(PeerProtocol::NormalizePortClaimHostOs(""), std::string(""));

        // B. MakePeerSyntheticPortHostId：确定性、合法、长度 [9, 16] 且永不与 8 位 Hex HostId 冲突（跨端字节级对齐）
        auto checkSynthetic = [](std::string_view input, std::string_view expectedExact = {}) {
            std::string id1 = PeerProtocol::MakePeerSyntheticPortHostId(input);
            std::string id2 = PeerProtocol::MakePeerSyntheticPortHostId(input);
            EXPECT_EQ(id1, id2);
            EXPECT_TRUE(id1.size() >= 9 && id1.size() <= 16);
            EXPECT_TRUE(BleProtocol::IsValidHostId(id1));
            EXPECT_TRUE(id1.rfind("PEER_", 0) == 0);
            EXPECT_TRUE(!BleProtocol::NormalizeDeviceId(id1).has_value()); // 永不与 8 位 Hex HostId 冲突
            if (!expectedExact.empty())
            {
                EXPECT_EQ(id1, std::string(expectedExact));
            }
        };
        checkSynthetic("877eeaaf", "PEER_877EEAAF");
        checkSynthetic("123e4567-e89b-12d3-a456-426614174000", "PEER_123E4567E89");
        checkSynthetic("win-1234-5678-90abcdef", "PEER_WIN12345678");
        checkSynthetic("", "PEER_LINK");
        checkSynthetic("---:::***", "PEER_LINK");
        checkSynthetic("a1", "PEER_A100");
        checkSynthetic("x", "PEER_X000");
        checkSynthetic("\xC3\xA9\xC3\xBC\xC3\xB1-9f0a", "PEER_9F0A");

        // C. ToJson / ParsePeerSmartPortClaim 单项编解码与非法值过滤
        {
            PeerProtocol::PeerSmartPortClaim raw{ "877e-eaaf", 29, "MacOS", true };
            auto jsonVal = PeerProtocol::ToJson(raw);
            auto parsed = PeerProtocol::ParsePeerSmartPortClaim(jsonVal);
            EXPECT_TRUE(parsed.has_value());
            EXPECT_EQ(parsed->smartMonitorId, std::string("877EEAAF"));
            EXPECT_EQ(parsed->port, 29);
            EXPECT_EQ(parsed->hostOs, std::string("mac"));
            EXPECT_TRUE(parsed->softDisconnected);

            // softDisconnected 缺省为 false
            auto noSd = PeerProtocol::Json::Parse(
                R"({"smartMonitorId":"aabbccdd","port":23,"hostOs":"windows"})");
            EXPECT_TRUE(noSd.has_value());
            auto parsedNoSd = PeerProtocol::ParsePeerSmartPortClaim(*noSd);
            EXPECT_TRUE(parsedNoSd.has_value());
            EXPECT_EQ(parsedNoSd->smartMonitorId, std::string("AABBCCDD"));
            EXPECT_EQ(parsedNoSd->port, 23);
            EXPECT_EQ(parsedNoSd->hostOs, std::string("win"));
            EXPECT_TRUE(!parsedNoSd->softDisconnected);

            // 非法 smartMonitorId / 非法 port / 非法 hostOs -> nullopt
            auto badId = PeerProtocol::Json::Parse(R"({"smartMonitorId":"ZZZZ","port":29,"hostOs":"mac"})");
            EXPECT_TRUE(!PeerProtocol::ParsePeerSmartPortClaim(*badId).has_value());
            auto badPort = PeerProtocol::Json::Parse(R"({"smartMonitorId":"877EEAAF","port":99,"hostOs":"mac"})");
            EXPECT_TRUE(!PeerProtocol::ParsePeerSmartPortClaim(*badPort).has_value());
            auto badOs = PeerProtocol::Json::Parse(R"({"smartMonitorId":"877EEAAF","port":29,"hostOs":"linux"})");
            EXPECT_TRUE(!PeerProtocol::ParsePeerSmartPortClaim(*badOs).has_value());
        }

        // D. PeerHostTopology 往返：过滤非法项、按 (smartMonitorId, port) 稳定排序去重
        {
            PeerProtocol::PeerHostTopology topo{};
            topo.hostId = "mac-host-01";
            topo.hostName = "MacBook";
            topo.os = "macos";
            topo.activeDisplayCount = 2;
            topo.smartPortClaims = {
                { "bb22-cc33", 29, "MacOS", false },
                { "invalid-id", 29, "mac", false },     // 应被过滤
                { "aa11bb22", 24, "win", true },
                { "aa11bb22", 23, "Windows", false },
                { "AA11BB22", 24, "mac", false },       // 与前面 (AA11BB22, 24) 重复，应去重保留首个
                { "aa11bb22", 88, "mac", false },       // 非法端口应被过滤
                { "cc33dd44", 30, "bsd", false },       // 非法 OS 应被过滤
            };

            std::string wire = PeerProtocol::SerializePeerHostTopology(topo);
            EXPECT_TRUE(wire.find("\"smartPortClaims\"") != std::string::npos);
            auto decoded = PeerProtocol::ParsePeerHostTopology(wire);
            EXPECT_TRUE(decoded.has_value());
            EXPECT_EQ(decoded->smartPortClaims.size(), size_t(3));
            EXPECT_EQ(decoded->smartPortClaims[0], (PeerProtocol::PeerSmartPortClaim{ "AA11BB22", 23, "win", false }));
            EXPECT_EQ(decoded->smartPortClaims[1], (PeerProtocol::PeerSmartPortClaim{ "AA11BB22", 24, "win", true }));
            EXPECT_EQ(decoded->smartPortClaims[2], (PeerProtocol::PeerSmartPortClaim{ "BB22CC33", 29, "mac", false }));
        }

        // E. 空 smartPortClaims（或全非法）省略字段；旧版 TopologyHello 缺字段兼容
        {
            PeerProtocol::PeerHostTopology emptyTopo{};
            emptyTopo.hostId = "win-host-01";
            emptyTopo.hostName = "DeskPC";
            emptyTopo.os = "windows";
            emptyTopo.activeDisplayCount = 1;
            std::string wireEmpty = PeerProtocol::SerializePeerHostTopology(emptyTopo);
            EXPECT_TRUE(wireEmpty.find("smartPortClaims") == std::string::npos);

            PeerProtocol::PeerHostTopology allInvalid = emptyTopo;
            allInvalid.smartPortClaims = { { "bad", 99, "bsd", false } };
            std::string wireInvalid = PeerProtocol::SerializePeerHostTopology(allInvalid);
            EXPECT_TRUE(wireInvalid.find("smartPortClaims") == std::string::npos);

            std::string legacyJson =
                R"({"hostId":"legacy-mac","hostName":"OldMac","os":"macos","activeDisplayCount":1,"displays":[]})";
            auto legacy = PeerProtocol::ParsePeerHostTopology(legacyJson);
            EXPECT_TRUE(legacy.has_value());
            EXPECT_EQ(legacy->hostId, std::string("legacy-mac"));
            EXPECT_TRUE(legacy->smartPortClaims.empty());
        }
    }

    // 26. PortHostAttributionEngine + PeerSmartPortClaim 合成租约 + DP 孤儿屏 unplugged 豁免闭环（异构 Win↔Mac & 同构 Win↔Win）
    void TestPortHostAttributionWithPeerSmartPortClaimsAndOrphanExempt()
    {
        using Engine = PortHostSync::PortHostAttributionEngine;

        // A. 异构 Win↔Mac：Mac 通过 PeerLink 声明 HDMI1(23)，Windows 孤儿 DP 屏（dbActive=true，显示器报 DP=29 hw.unplugged）
        //    通过注入合成租约 + DP 豁免进 pluggedPorts，成功锁定 29 并保留 Mac(23) + Win(29) 双徽标
        {
            PeerProtocol::PeerSmartPortClaim macClaim{ "877EEAAF", 23, "mac", false };
            std::string const peerToken = PeerProtocol::MakePeerSyntheticPortHostId("mac-host-uuid-01");

            Engine::Input in{};
            in.localOs = BleProtocol::ConnectedHostOS::Win;
            in.localHostId = "11223344";
            in.localPhysicalLink = SystemDisplay::DisplayTransportFamily::Dp; // 来自孤儿非活动物理屏
            in.currentSource = 23; // 画面当前在 Mac
            in.supportedPorts = { 29, 23, 24 };
            // 原始硬件仅报 HDMI1(23) plugged，DP(29) 因显卡关停输出报 hw.unplugged；先验算未豁免前 Rule 3 会判空
            in.pluggedPorts = std::vector<int>{ 23 };
            in.existingLeases = {
                PortHostSync::PortHostLease{ macClaim.port, BleProtocol::ConnectedHostOS::Mac, peerToken, 0 }
            };
            auto withoutExempt = Engine::Evaluate(in);
            EXPECT_TRUE(!withoutExempt.lockedLocalPort.has_value());
            EXPECT_EQ(withoutExempt.displayPortHosts.at(23), BleProtocol::ConnectedHostOS::Mac);

            // 豁免唯一 DP 候选 29 进入 pluggedPorts -> 立刻锁定 Windows=29，且不丢失 Mac(23)
            in.pluggedPorts = std::vector<int>{ 23, 29 };
            auto withExempt = Engine::Evaluate(in);
            EXPECT_EQ(withExempt.action, Engine::ActionKind::Claim);
            EXPECT_EQ(withExempt.lockedLocalPort, std::optional<int>(29));
            EXPECT_EQ(withExempt.displayPortHosts.size(), size_t(2));
            EXPECT_EQ(withExempt.displayPortHosts.at(23), BleProtocol::ConnectedHostOS::Mac);
            EXPECT_EQ(withExempt.displayPortHosts.at(29), BleProtocol::ConnectedHostOS::Win);
        }

        // B. 同构 Win↔Win：对端 Windows (peerHostId="AABBCCDD") 软断开 DP(29) 且显示器报 DP=29 hw.unplugged，
        //    本机 Windows (hostId="11223344") 经 HDMI 接 HDMI1(23) -> 合成租约 PEER_AABBCCDD 绝不与本机 hostId 冲突，
        //    同时保护对端 29 不被 plugged 剪除，双端均正确展示 Win 徽标且真实 Settings.Global 不含合成租约
        {
            PeerProtocol::PeerSmartPortClaim peerWinClaim{ "877EEAAF", 29, "win", true };
            std::string const peerToken = PeerProtocol::MakePeerSyntheticPortHostId("AABBCCDD");
            EXPECT_TRUE(peerToken != "11223344");

            std::vector<PortHostSync::PortHostLease> realMonitorLeases = {
                PortHostSync::PortHostLease{ 23, BleProtocol::ConnectedHostOS::Win, "11223344", 1000 }
            };
            std::vector<PortHostSync::PortHostLease> evalLeases = realMonitorLeases;
            evalLeases.push_back(PortHostSync::PortHostLease{ peerWinClaim.port, BleProtocol::ConnectedHostOS::Win, peerToken, 0 });

            Engine::Input in{};
            in.localOs = BleProtocol::ConnectedHostOS::Win;
            in.localHostId = "11223344";
            in.localPhysicalLink = SystemDisplay::DisplayTransportFamily::Hdmi;
            in.currentSource = 23;
            in.supportedPorts = { 29, 23, 24 };
            // 对端软断开 DP(29) 已被 PeerLink 豁免进 pluggedPorts
            in.pluggedPorts = std::vector<int>{ 23, 29 };
            in.existingLeases = evalLeases;
            in.previousLockedLocalPort = 23;

            auto decision = Engine::Evaluate(in);
            EXPECT_EQ(decision.action, Engine::ActionKind::Claim);
            EXPECT_EQ(decision.lockedLocalPort, std::optional<int>(23));
            EXPECT_EQ(decision.displayPortHosts.size(), size_t(2));
            EXPECT_EQ(decision.displayPortHosts.at(23), BleProtocol::ConnectedHostOS::Win);
            EXPECT_EQ(decision.displayPortHosts.at(29), BleProtocol::ConnectedHostOS::Win);

            // 验证写盘路径仅使用 realMonitorLeases：Settings.Global 序列化结果绝不含 PEER_ 合成租约
            auto written = PortHostSync::ApplyClaimToLeases(
                realMonitorLeases, decision.actionSource, BleProtocol::ConnectedHostOS::Win, "11223344", 1005);
            std::string encoded = PortHostSync::SerializeSettingsGlobal(written);
            EXPECT_TRUE(encoded.find("PEER_") == std::string::npos);
            EXPECT_EQ(encoded, std::string("23:win:11223344:1005"));
        }

        // C. 双 HDMI 孤儿屏恢复 lastKnownLocalPort(24)：两口 HDMI(23/24) 均未占用时，通过 Rule 2 精准恢复 24
        {
            Engine::Input in{};
            in.localOs = BleProtocol::ConnectedHostOS::Win;
            in.localHostId = "11223344";
            in.localPhysicalLink = SystemDisplay::DisplayTransportFamily::Hdmi;
            in.currentSource = 29; // 当前画面在 Mac DP(29)
            in.supportedPorts = { 29, 23, 24 };
            in.pluggedPorts = std::vector<int>{ 29, 23, 24 };
            in.existingLeases = {
                PortHostSync::PortHostLease{ 29, BleProtocol::ConnectedHostOS::Mac, "PEER_MAC00001", 0 }
            };
            in.previousLockedLocalPort = 24; // 由 lastKnownLocalPort + ResolveInactiveExemptPort 校验后注入

            auto decision = Engine::Evaluate(in);
            EXPECT_EQ(decision.action, Engine::ActionKind::Claim);
            EXPECT_EQ(decision.lockedLocalPort, std::optional<int>(24));
            EXPECT_EQ(decision.displayPortHosts.at(24), BleProtocol::ConnectedHostOS::Win);
            EXPECT_EQ(decision.displayPortHosts.at(29), BleProtocol::ConnectedHostOS::Mac);
        }

        // D. rawPortHosts 隔离回归：PeerLink 断连后不得将此前叠加的合成 Mac 徽标回灌给归属引擎，徽标 100% 即时消失
        {
            // 显示器原始 BLE 上报仅有本机 Win(29)（Mac 口 23 因旧 APK 或未上报不在 rawPortHosts 中）
            std::unordered_map<int, BleProtocol::ConnectedHostOS> rawPortHosts{
                { 29, BleProtocol::ConnectedHostOS::Win }
            };
            std::string const peerToken = PeerProtocol::MakePeerSyntheticPortHostId("mac-peer-01");

            // PeerLink 在线时：叠加 Mac(23) 合成租约 -> displayPortHosts 同时展示 Win(29) 与 Mac(23)
            Engine::Input onlineIn{};
            onlineIn.localOs = BleProtocol::ConnectedHostOS::Win;
            onlineIn.localHostId = "11223344";
            onlineIn.localPhysicalLink = SystemDisplay::DisplayTransportFamily::Dp;
            onlineIn.currentSource = 29;
            onlineIn.supportedPorts = { 29, 23, 24 };
            onlineIn.pluggedPorts = std::vector<int>{ 29, 23 };
            onlineIn.reportedPortHosts = rawPortHosts;
            onlineIn.existingLeases = {
                PortHostSync::PortHostLease{ 23, BleProtocol::ConnectedHostOS::Mac, peerToken, 0 }
            };
            onlineIn.previousLockedLocalPort = 29;

            auto onlineDec = Engine::Evaluate(onlineIn);
            EXPECT_EQ(onlineDec.displayPortHosts.size(), size_t(2));
            EXPECT_EQ(onlineDec.displayPortHosts.at(29), BleProtocol::ConnectedHostOS::Win);
            EXPECT_EQ(onlineDec.displayPortHosts.at(23), BleProtocol::ConnectedHostOS::Mac);

            // PeerLink 断连后：existingLeases 清空；因为喂给引擎的是纯净 rawPortHosts（非 overlaid portHosts），
            // 合成 Mac(23) 徽标必须 100% 即时消失，仅保留真实 Win(29)
            Engine::Input offlineIn = onlineIn;
            offlineIn.existingLeases.clear();
            offlineIn.reportedPortHosts = rawPortHosts;
            auto offlineDec = Engine::Evaluate(offlineIn);
            EXPECT_EQ(offlineDec.displayPortHosts.size(), size_t(1));
            EXPECT_EQ(offlineDec.displayPortHosts.at(29), BleProtocol::ConnectedHostOS::Win);
            EXPECT_TRUE(offlineDec.displayPortHosts.find(23) == offlineDec.displayPortHosts.end());
        }
    }

    void TestLocalSeamWarpEngineAndHysteresisAndSoftKvmSuppression()
    {
        using namespace LocalSeamWarp;

        // 1. 异构 PPI 推荐判定：> 5% 推荐 vs 恰好 5% 不推荐 vs 跨机不推荐
        LocalSeamDisplay left{};
        left.hostId = "win-local";
        left.displayKey = "disp-27";
        left.boundsX = 0.0;
        left.boundsY = 0.0;
        left.boundsW = 2560.0;
        left.boundsH = 1440.0;
        left.xMm = 0.0;
        left.yMm = 0.0;
        left.widthMm = 597.0;
        left.heightMm = 336.0;
        left.pixelWidth = 3840;
        left.pixelHeight = 2160;
        left.isActive = true;

        LocalSeamDisplay right{};
        right.hostId = "win-local";
        right.displayKey = "disp-14";
        right.boundsX = 2560.0;
        right.boundsY = 200.0;
        right.boundsW = 1512.0;
        right.boundsH = 982.0;
        right.xMm = 597.0;
        right.yMm = 70.0;
        right.widthMm = 302.0;
        right.heightMm = 196.0;
        right.pixelWidth = 3024;
        right.pixelHeight = 1964;
        right.isActive = true;

        EXPECT_TRUE(ShouldRecommendLocalSeamWarp(std::vector<LocalSeamDisplay>{ left, right }, "win-local"));

        // 恰好 5.0%（100 PPI vs 95 PPI）不推荐
        PeerProtocol::UnifiedDisplayPlacement eqA{};
        eqA.hostId = "win-local";
        eqA.displayKey = "a";
        eqA.widthMm = 254.0;
        eqA.heightMm = 254.0;
        eqA.logicalW = 1000.0;
        eqA.logicalH = 1000.0;
        eqA.xMm = 0.0;
        eqA.yMm = 0.0;

        PeerProtocol::UnifiedDisplayPlacement eqB = eqA;
        eqB.displayKey = "b";
        eqB.logicalW = 950.0;
        eqB.logicalH = 950.0;
        eqB.xMm = 254.0;
        EXPECT_TRUE(!ShouldRecommendLocalSeamWarp(std::vector<PeerProtocol::UnifiedDisplayPlacement>{ eqA, eqB }, "win-local"));

        // 5.2%（100 PPI vs 94.8 PPI）推荐
        eqB.logicalW = 948.0;
        eqB.logicalH = 948.0;
        EXPECT_TRUE(ShouldRecommendLocalSeamWarp(std::vector<PeerProtocol::UnifiedDisplayPlacement>{ eqA, eqB }, "win-local"));

        // 跨主机屏（即使 PPI 差 40%）绝不触发本机推荐
        PeerProtocol::UnifiedDisplayPlacement peerDisp = eqA;
        peerDisp.hostId = "mac-peer";
        peerDisp.displayKey = "p1";
        peerDisp.logicalW = 600.0;
        peerDisp.logicalH = 600.0;
        peerDisp.xMm = 254.0;
        EXPECT_TRUE(!ShouldRecommendLocalSeamWarp(std::vector<PeerProtocol::UnifiedDisplayPlacement>{ eqA, peerDisp }));

        // 2. 物理毫米线性映射精度、Clamp 边界与 NaN/Inf 安全兜底
        auto mid = MapPhysicalMmToTarget(168.0, 200.0, 982.0, 70.0, 196.0);
        EXPECT_TRUE(mid.has_value());
        EXPECT_NEAR(*mid, 691.0, 1e-6);

        auto low = MapPhysicalMmToTarget(10.0, 200.0, 982.0, 70.0, 196.0);
        EXPECT_TRUE(low.has_value());
        EXPECT_NEAR(*low, 200.0, 1e-6);

        auto high = MapPhysicalMmToTarget(320.0, 200.0, 982.0, 70.0, 196.0);
        EXPECT_TRUE(high.has_value());
        EXPECT_NEAR(*high, 1182.0, 1e-6);

        EXPECT_TRUE(!MapPhysicalMmToTarget(100.0, 0.0, 1000.0, 0.0, 0.0).has_value());
        EXPECT_TRUE(!MapPhysicalMmToTarget(100.0, 0.0, 1000.0, 0.0, -50.0).has_value());
        EXPECT_TRUE(!MapPhysicalMmToTarget(std::nan(""), 0.0, 1000.0, 0.0, 200.0).has_value());
        EXPECT_TRUE(!MapPhysicalMmToTarget(INFINITY, 0.0, 1000.0, 0.0, 200.0).has_value());

        // 3. 引擎只识别 intraHost 接缝，忽略混入的跨机屏
        LocalSeamDisplay peerLocal{};
        peerLocal.hostId = "mac-peer";
        peerLocal.displayKey = "mac-1";
        peerLocal.boundsX = 4072.0;
        peerLocal.boundsY = 0.0;
        peerLocal.boundsW = 1920.0;
        peerLocal.boundsH = 1080.0;
        peerLocal.xMm = 899.0;
        peerLocal.yMm = 0.0;
        peerLocal.widthMm = 527.0;
        peerLocal.heightMm = 296.0;
        peerLocal.isActive = true;

        LocalSeamWarpConfig cfg{};
        cfg.cooldownMs = 100;
        cfg.hysteresisDistancePx = 12.0;
        cfg.entryInsetPx = 1.0;

        LocalSeamWarpEngine engine("win-local", { left, right, peerLocal }, cfg);
        EXPECT_EQ(engine.IntraHostSeams().size(), size_t(1));

        // 4. Toggle 模式下 ArmedLocal 不再静音本机双屏接缝；CrossedToPeer / ControlledByPeer 100% 静音让位并清空追踪基准
        EXPECT_TRUE(!IsSuppressedBySoftKvm(SoftKvm::KvmState::ArmedLocal));
        EXPECT_TRUE(IsSuppressedBySoftKvm(SoftKvm::KvmState::CrossedToPeer));
        EXPECT_TRUE(IsSuppressedBySoftKvm(SoftKvm::KvmState::ControlledByPeer));
        EXPECT_TRUE(!IsSuppressedBySoftKvm(SoftKvm::KvmState::Locked));
        EXPECT_TRUE(!IsSuppressedBySoftKvm(SoftKvm::KvmState::BlockedNoPeerDisplay));

        EXPECT_TRUE(!engine.ProcessCursorMove(Point2D{ 2550.0, 720.0 }, 1000, SoftKvm::KvmState::Locked).has_value());
        EXPECT_TRUE(engine.ProcessCursorMove(Point2D{ 2562.0, 720.0 }, 1010, SoftKvm::KvmState::ArmedLocal).has_value());
        EXPECT_TRUE(!engine.ProcessCursorMove(Point2D{ 2562.0, 720.0 }, 1020, SoftKvm::KvmState::CrossedToPeer).has_value());
        EXPECT_TRUE(!engine.ProcessCursorMove(Point2D{ 2562.0, 720.0 }, 1030, true).has_value());

        // 5. Soft KVM 恢复 Locked -> 首帧重新锚定不误跳，随后（离开 12px 滞回带且超过冷却期）正常跨接缝重映射
        EXPECT_TRUE(!engine.ProcessCursorMove(Point2D{ 2540.0, 720.0 }, 1235, SoftKvm::KvmState::Locked).has_value());
        auto firstWarp = engine.ProcessCursorMove(Point2D{ 2562.0, 720.0 }, 1240, SoftKvm::KvmState::Locked);
        EXPECT_TRUE(firstWarp.has_value());
        EXPECT_EQ(firstWarp->sourceDisplayKey, std::string("disp-27"));
        EXPECT_EQ(firstWarp->targetDisplayKey, std::string("disp-14"));
        EXPECT_NEAR(firstWarp->mappedPhysicalMm, 168.0, 1e-4);
        EXPECT_NEAR(firstWarp->warpedPoint.y, 691.0, 1e-4);

        // 6. 防回弹冷却窗 + 方向滞回：高频边界来回抖动 20 次零反弹
        int jitterWarps = 0;
        for (int step = 0; step < 20; ++step)
        {
            int64_t const ts = 1045 + step * 20;
            double const x = (step % 2 == 0) ? 2558.0 : 2562.0;
            if (engine.ProcessCursorMove(Point2D{ x, firstWarp->warpedPoint.y }, ts, SoftKvm::KvmState::Locked).has_value())
            {
                ++jitterWarps;
            }
        }
        EXPECT_EQ(jitterWarps, 0);

        // 深入目标屏 >= 12px 解除滞回后，在冷却窗外反向跨回 -> 触发对称反向重映射
        EXPECT_TRUE(!engine.ProcessCursorMove(Point2D{ 2585.0, firstWarp->warpedPoint.y }, 1600, SoftKvm::KvmState::Locked).has_value());
        EXPECT_TRUE(engine.ActiveLatch().has_value() && engine.ActiveLatch()->hasClearedHysteresis);

        auto reverseWarp = engine.ProcessCursorMove(Point2D{ 2556.0, firstWarp->warpedPoint.y }, 1620, SoftKvm::KvmState::Locked);
        EXPECT_TRUE(reverseWarp.has_value());
        EXPECT_EQ(reverseWarp->sourceDisplayKey, std::string("disp-14"));
        EXPECT_EQ(reverseWarp->targetDisplayKey, std::string("disp-27"));
        EXPECT_NEAR(reverseWarp->warpedPoint.y, 720.0, 1e-3);
    }

    void TestSanitizedDiagnosticReportBuilder()
    {
        using namespace DiagnosticReport;

        SanitizationContext ctx{};
        ctx.hostName = "Zhang-PC.local";
        ctx.userName = "zhangsan";
        ctx.fullUserName = "Zhang San";
        ctx.knownSerialNumbers = { "CN0ABC987654", "DEADBEEF01" };
        ctx.rawAudioDeviceNames = { "Zhang's AirPods Pro" };

        auto audioCat = ClassifyAudioOutput("Bluetooth", "Zhang's AirPods Pro");
        EXPECT_EQ(audioCat, AudioOutputCategory::Bluetooth);
        EXPECT_EQ(ClassifyAudioOutput("HDMI", "DELL U2723QE"), AudioOutputCategory::HdmiDp);
        EXPECT_EQ(ClassifyAudioOutput("Built-in", "Internal Speakers"), AudioOutputCategory::BuiltIn);

        DisplayReportEntry d1{};
        d1.edidVendorCode = "DEL";
        d1.modelName = "U2723QE S/N:CN0ABC987654";
        d1.resolutionWidth = 3840;
        d1.resolutionHeight = 2160;
        d1.physicalWidthMm = 597.0;
        d1.physicalHeightMm = 336.0;
        d1.controlTier = ControlTier::Tier2;
        d1.supportedVcpCodes = { 0x10, 0x12, 0x60, 0x62, 0x8D };
        d1.hdrState = HdrState::HdrActive;
        d1.capabilitiesNote = "ip=192.168.1.42:5555 alt=10.0.0.5 v6=fe80::1a2b:3c4d:5e6f:7890%en0 host=Zhang-PC.local user=zhangsan edid=61A9:27B3:DEADBEEF win=C:\\Users\\zhangsan\\AppData\\Local\\midisplay.log unix=/Users/zhangsan/midisplay.log bt=Zhang's AirPods Pro";

        DisplayReportEntry d2{};
        d2.edidVendorCode = "XMI27B3";
        d2.modelName = "Redmi G Pro 27U";
        d2.resolutionWidth = 3840;
        d2.resolutionHeight = 2160;
        d2.physicalWidthMm = 597.0;
        d2.physicalHeightMm = 336.0;
        d2.controlTier = ControlTier::Tier1;
        d2.supportedVcpCodes = { 0x10, 0x60, 0x62 };
        d2.hdrState = HdrState::Sdr;

        ReportInput in{};
        in.appVersion = "1.4.0";
        in.osPlatform = "Windows";
        in.osVersion = "Windows 11 24H2 (10.0.26100.1742)";
        in.displays = { d1, d2 };
        in.defaultAudioOutputCategory = audioCat;
        in.audioRoutingPolicy = "FollowActiveDisplay (from Zhang's AirPods Pro)";
        in.localSeamWarpEnabled = true;
        in.localSeamWarpRecommended = true;

        auto report = BuildSanitizedReport(in, ctx);
        std::string const& md = report.markdown;
        std::string const lowerMd = Detail::ToLowerAscii(md);

        // 1. 完整性校验
        EXPECT_TRUE(md.find("1.4.0") != std::string::npos);
        EXPECT_TRUE(md.find("Windows 11 24H2 (10.0.26100.1742)") != std::string::npos);
        EXPECT_TRUE(md.find("`DEL`") != std::string::npos);
        EXPECT_TRUE(md.find("`XMI`") != std::string::npos);
        EXPECT_TRUE(md.find("3840x2160") != std::string::npos);
        EXPECT_TRUE(md.find("597x336 mm") != std::string::npos);
        EXPECT_TRUE(md.find("Tier 1") != std::string::npos);
        EXPECT_TRUE(md.find("Tier 2") != std::string::npos);
        EXPECT_TRUE(md.find("0x10, 0x12, 0x60, 0x62, 0x8D") != std::string::npos);
        EXPECT_TRUE(md.find("HDR Active") != std::string::npos);
        EXPECT_TRUE(md.find("`Bluetooth`") != std::string::npos);
        EXPECT_TRUE(md.find("FollowActiveDisplay") != std::string::npos);
        EXPECT_TRUE(md.find("`Enabled`") != std::string::npos);

        // 2. 隐私红线零泄露校验
        char const* forbidden[] = {
            "192.168.1.42",
            "10.0.0.5",
            "fe80::1a2b",
            "zhang-pc",
            "zhangsan",
            "zhang san",
            "cn0abc987654",
            "deadbeef",
            "c:\\users\\",
            "/users/",
            "midisplay.log",
            "airpods"
        };
        for (char const* secret : forbidden)
        {
            EXPECT_TRUE(lowerMd.find(secret) == std::string::npos);
        }

        // 3. 合法非敏感字符串不被误伤
        std::string const safeSample = "Windows 11 24H2 (10.0.26100.1742) HDMI/DP DDC/CI HDR/EDR";
        EXPECT_EQ(SanitizeDiagnosticText(safeSample, ctx), safeSample);

        // 4. 方括号 IPv6、IPv4-mapped IPv6、尾句点 IPv4、Serial Number: XXX、UNC 路径与中文个人耳机名脱敏
        std::string const extra = SanitizeDiagnosticText(
            "link=[fe80::1]:19527 mapped=::ffff:192.168.1.5 dot=10.0.0.1. Serial Number: C02XK1ABCD12 unc=\\\\filesrv\\share\\secret.txt bt=\xE5\xBC\xA0\xE4\xB8\x89\xE7\x9A\x84 AirPods Max",
            ctx);
        EXPECT_TRUE(extra.find("168.1.5") == std::string::npos);
        EXPECT_TRUE(extra.find("10.0.0.1") == std::string::npos);
        EXPECT_TRUE(extra.find("C02XK1ABCD12") == std::string::npos);
        EXPECT_TRUE(extra.find("fe80::1") == std::string::npos);
        EXPECT_TRUE(extra.find("filesrv") == std::string::npos);
        EXPECT_TRUE(extra.find("secret.txt") == std::string::npos);
        EXPECT_TRUE(extra.find("AirPods") == std::string::npos);
    }

    void TestDisplayBrightnessWireCodecsAndDescriptorPercent()
    {
        // 1. Opcode registration & 12B plain frame round-trip for 0x16 / 0x17
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::DisplayBrightnessStep), 0x16u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::DisplayBrightnessHud), 0x17u);

        // 2. 0x16 DisplayBrightnessStep: pure cursor step (optional fields omitted)
        PeerProtocol::DisplayBrightnessStep cursorStep{};
        cursorStep.senderHostId = "mac-host-01";
        cursorStep.direction = 1;
        cursorStep.isRepeat = true;
        cursorStep.released = false;
        std::string const cursorJson = PeerProtocol::SerializeDisplayBrightnessStep(cursorStep);
        EXPECT_TRUE(cursorJson.find("targetDisplayKey") == std::string::npos);
        EXPECT_TRUE(cursorJson.find("physicalGroupId") == std::string::npos);
        EXPECT_TRUE(cursorJson.find("targetPercent") == std::string::npos);
        auto parsedCursor = PeerProtocol::ParseDisplayBrightnessStep(cursorJson);
        EXPECT_TRUE(parsedCursor.has_value());
        EXPECT_EQ(*parsedCursor, cursorStep);

        // 3. 0x16 DisplayBrightnessStep: slider absolute percent + targetDisplayKey + physicalGroupId + relayExecutionOnly
        PeerProtocol::DisplayBrightnessStep sliderStep{};
        sliderStep.senderHostId = "win-host-02";
        sliderStep.direction = 0;
        sliderStep.isRepeat = false;
        sliderStep.released = false;
        sliderStep.targetDisplayKey = "05AC:9227";
        sliderStep.physicalGroupId = "grp-12ab34cd";
        sliderStep.targetPercent = 65;
        sliderStep.relayExecutionOnly = true;
        std::string const sliderJson = PeerProtocol::SerializeDisplayBrightnessStep(sliderStep);
        EXPECT_TRUE(sliderJson.find(R"("targetDisplayKey":"05AC:9227")") != std::string::npos);
        EXPECT_TRUE(sliderJson.find(R"("physicalGroupId":"grp-12ab34cd")") != std::string::npos);
        EXPECT_TRUE(sliderJson.find(R"("targetPercent":65)") != std::string::npos);
        EXPECT_TRUE(sliderJson.find(R"("relayExecutionOnly":true)") != std::string::npos);
        auto parsedSlider = PeerProtocol::ParseDisplayBrightnessStep(sliderJson);
        EXPECT_TRUE(parsedSlider.has_value());
        EXPECT_EQ(*parsedSlider, sliderStep);

        // 4. 0x16 tolerant parsing: missing optional fields, null / -1 targetPercent, direction & percent clamping
        auto parsedNulls = PeerProtocol::ParseDisplayBrightnessStep(
            R"({"senderHostId":"h1","direction":9,"targetPercent":null,"released":true})");
        EXPECT_TRUE(parsedNulls.has_value());
        EXPECT_EQ(parsedNulls->senderHostId, "h1");
        EXPECT_EQ(parsedNulls->direction, 1);
        EXPECT_TRUE(parsedNulls->released);
        EXPECT_TRUE(!parsedNulls->isRepeat);
        EXPECT_TRUE(parsedNulls->targetDisplayKey.empty());
        EXPECT_TRUE(parsedNulls->physicalGroupId.empty());
        EXPECT_TRUE(!parsedNulls->targetPercent.has_value());
        EXPECT_TRUE(!parsedNulls->relayExecutionOnly);

        auto parsedNeg = PeerProtocol::ParseDisplayBrightnessStep(
            R"({"direction":-42,"targetPercent":-1})");
        EXPECT_TRUE(parsedNeg.has_value());
        EXPECT_EQ(parsedNeg->direction, -1);
        EXPECT_TRUE(!parsedNeg->targetPercent.has_value());

        auto parsedClamped = PeerProtocol::ParseDisplayBrightnessStep(
            R"({"direction":0,"targetPercent":145})");
        EXPECT_TRUE(parsedClamped.has_value());
        EXPECT_EQ(parsedClamped->targetPercent, std::optional<int>(100));

        PeerProtocol::DisplayBrightnessStep outOfRangeStep{};
        outOfRangeStep.direction = -7;
        outOfRangeStep.targetPercent = -1;
        auto clampedStepJson = PeerProtocol::SerializeDisplayBrightnessStep(outOfRangeStep);
        EXPECT_TRUE(clampedStepJson.find("targetPercent") == std::string::npos);
        auto reparsedOutOfRange = PeerProtocol::ParseDisplayBrightnessStep(clampedStepJson);
        EXPECT_TRUE(reparsedOutOfRange.has_value());
        EXPECT_EQ(reparsedOutOfRange->direction, -1);
        EXPECT_TRUE(!reparsedOutOfRange->targetPercent.has_value());
        EXPECT_TRUE(!PeerProtocol::ParseDisplayBrightnessStep("[]").has_value());

        // 5. 0x17 DisplayBrightnessHud: standard percent & long-press countdown
        PeerProtocol::DisplayBrightnessHud basicHud{};
        basicHud.senderHostId = "mac-host-01";
        basicHud.targetDisplayKey = "DEL4192#1234";
        basicHud.monitorName = "Redmi 27U";
        basicHud.percent = 72;
        std::string const basicHudJson = PeerProtocol::SerializeDisplayBrightnessHud(basicHud);
        EXPECT_TRUE(basicHudJson.find("physicalGroupId") == std::string::npos);
        EXPECT_TRUE(basicHudJson.find("holdRemainingSec") == std::string::npos);
        EXPECT_TRUE(basicHudJson.find("holdProgress") == std::string::npos);
        auto parsedBasicHud = PeerProtocol::ParseDisplayBrightnessHud(basicHudJson);
        EXPECT_TRUE(parsedBasicHud.has_value());
        EXPECT_EQ(*parsedBasicHud, basicHud);

        PeerProtocol::DisplayBrightnessHud holdHud = basicHud;
        holdHud.physicalGroupId = "grp-12ab34cd";
        holdHud.percent = 0;
        holdHud.holdRemainingSec = 2;
        holdHud.holdProgress = 0.65;
        std::string const holdHudJson = PeerProtocol::SerializeDisplayBrightnessHud(holdHud);
        auto parsedHoldHud = PeerProtocol::ParseDisplayBrightnessHud(holdHudJson);
        EXPECT_TRUE(parsedHoldHud.has_value());
        EXPECT_EQ(parsedHoldHud->physicalGroupId, "grp-12ab34cd");
        EXPECT_EQ(parsedHoldHud->percent, 0);
        EXPECT_EQ(parsedHoldHud->holdRemainingSec, std::optional<int>(2));
        EXPECT_TRUE(parsedHoldHud->holdProgress.has_value());
        EXPECT_NEAR(*parsedHoldHud->holdProgress, 0.65, 1e-6);

        // 0x17 null optional fields & clamping
        auto parsedHudNulls = PeerProtocol::ParseDisplayBrightnessHud(
            R"({"senderHostId":"s1","targetDisplayKey":"k1","monitorName":"M","percent":150,"holdRemainingSec":null,"holdProgress":null})");
        EXPECT_TRUE(parsedHudNulls.has_value());
        EXPECT_EQ(parsedHudNulls->percent, 100);
        EXPECT_TRUE(!parsedHudNulls->holdRemainingSec.has_value());
        EXPECT_TRUE(!parsedHudNulls->holdProgress.has_value());

        auto parsedHudClamp = PeerProtocol::ParseDisplayBrightnessHud(
            R"({"percent":-10,"holdRemainingSec":-3,"holdProgress":1.8})");
        EXPECT_TRUE(parsedHudClamp.has_value());
        EXPECT_EQ(parsedHudClamp->percent, 0);
        EXPECT_EQ(parsedHudClamp->holdRemainingSec, std::optional<int>(0));
        EXPECT_TRUE(parsedHudClamp->holdProgress.has_value());
        EXPECT_NEAR(*parsedHudClamp->holdProgress, 1.0, 1e-6);
        EXPECT_TRUE(!PeerProtocol::ParseDisplayBrightnessHud("123").has_value());

        // PlainFrameStreamDecoder round-trip for 0x16 & 0x17
        auto f16 = PeerProtocol::EncodePlainFrame(
            PeerProtocol::PeerMessageType::DisplayBrightnessStep,
            reinterpret_cast<uint8_t const*>(sliderJson.data()), sliderJson.size(), 0, 10);
        auto f17 = PeerProtocol::EncodePlainFrame(
            PeerProtocol::PeerMessageType::DisplayBrightnessHud,
            reinterpret_cast<uint8_t const*>(holdHudJson.data()), holdHudJson.size(), 0, 11);
        EXPECT_TRUE(f16.has_value() && f17.has_value());
        std::vector<uint8_t> wire;
        wire.insert(wire.end(), f16->begin(), f16->end());
        wire.insert(wire.end(), f17->begin(), f17->end());
        PeerProtocol::PlainFrameStreamDecoder dec;
        std::vector<PeerProtocol::PlainFrame> decoded;
        EXPECT_TRUE(dec.Feed(wire.data(), wire.size(), decoded));
        EXPECT_EQ(decoded.size(), 2u);
        EXPECT_EQ(decoded[0].header.msgType, PeerProtocol::PeerMessageType::DisplayBrightnessStep);
        EXPECT_EQ(decoded[1].header.msgType, PeerProtocol::PeerMessageType::DisplayBrightnessHud);
        auto f16Step = PeerProtocol::ParseDisplayBrightnessStep(
            std::string_view(reinterpret_cast<char const*>(decoded[0].payload.data()), decoded[0].payload.size()));
        auto f17Hud = PeerProtocol::ParseDisplayBrightnessHud(
            std::string_view(reinterpret_cast<char const*>(decoded[1].payload.data()), decoded[1].payload.size()));
        EXPECT_TRUE(f16Step.has_value() && *f16Step == sliderStep);
        EXPECT_TRUE(f17Hud.has_value() && f17Hud->holdRemainingSec == std::optional<int>(2));

        // 6. PeerDisplayDescriptor::brightnessPercent serialization/omission & parsing
        PeerProtocol::PeerDisplayDescriptor desc{};
        desc.displayKey = "disp-1";
        desc.name = "Monitor";
        EXPECT_EQ(desc.brightnessPercent, -1);
        auto omitJson = PeerProtocol::Json::Stringify(PeerProtocol::ToJson(desc));
        EXPECT_TRUE(omitJson.find("brightnessPercent") == std::string::npos);
        auto parsedOmit = PeerProtocol::ParsePeerDisplayDescriptor(*PeerProtocol::Json::Parse(omitJson));
        EXPECT_TRUE(parsedOmit.has_value() && parsedOmit->brightnessPercent == -1);

        desc.brightnessPercent = 101;
        EXPECT_TRUE(PeerProtocol::Json::Stringify(PeerProtocol::ToJson(desc)).find("brightnessPercent") == std::string::npos);

        for (int pct : { 0, 58, 100 })
        {
            desc.brightnessPercent = pct;
            auto pctJson = PeerProtocol::Json::Stringify(PeerProtocol::ToJson(desc));
            EXPECT_TRUE(pctJson.find("\"brightnessPercent\":" + std::to_string(pct)) != std::string::npos);
            auto parsedPct = PeerProtocol::ParsePeerDisplayDescriptor(*PeerProtocol::Json::Parse(pctJson));
            EXPECT_TRUE(parsedPct.has_value() && parsedPct->brightnessPercent == pct);
        }

        auto parsedBadHigh = PeerProtocol::ParsePeerDisplayDescriptor(
            *PeerProtocol::Json::Parse(R"({"displayKey":"d","brightnessPercent":105})"));
        auto parsedBadLow = PeerProtocol::ParsePeerDisplayDescriptor(
            *PeerProtocol::Json::Parse(R"({"displayKey":"d","brightnessPercent":-2})"));
        auto parsedNullPct = PeerProtocol::ParsePeerDisplayDescriptor(
            *PeerProtocol::Json::Parse(R"({"displayKey":"d","brightnessPercent":null})"));
        EXPECT_TRUE(parsedBadHigh.has_value() && parsedBadHigh->brightnessPercent == -1);
        EXPECT_TRUE(parsedBadLow.has_value() && parsedBadLow->brightnessPercent == -1);
        EXPECT_TRUE(parsedNullPct.has_value() && parsedNullPct->brightnessPercent == -1);
    }

    void TestPhysicalTopologySwitchKindRemoteLightAnchoredLabelsAndGuards()
    {
        using PhysicalTopology::HardwareSwitchKind;

        // 1. HardwareSwitchKind string conversions
        EXPECT_EQ(PhysicalTopology::HardwareSwitchKindToString(HardwareSwitchKind::None), "none");
        EXPECT_EQ(PhysicalTopology::HardwareSwitchKindToString(HardwareSwitchKind::Smart), "smart");
        EXPECT_EQ(PhysicalTopology::HardwareSwitchKindToString(HardwareSwitchKind::Ddc), "ddc");
        EXPECT_EQ(PhysicalTopology::HardwareSwitchKindToString(HardwareSwitchKind::PeerDdc), "peerDdc");
        EXPECT_EQ(PhysicalTopology::ParseHardwareSwitchKind("smart"), HardwareSwitchKind::Smart);
        EXPECT_EQ(PhysicalTopology::ParseHardwareSwitchKind("ddc"), HardwareSwitchKind::Ddc);
        EXPECT_EQ(PhysicalTopology::ParseHardwareSwitchKind("peerDdc"), HardwareSwitchKind::PeerDdc);
        EXPECT_EQ(PhysicalTopology::ParseHardwareSwitchKind("unknown"), HardwareSwitchKind::None);

        auto makeDesc = [](
            std::string key,
            std::string name,
            std::string pnp,
            uint32_t serial,
            std::string transport,
            bool active,
            bool isSmart,
            std::string smartId,
            bool supportsDdc,
            int anchoredVcp60,
            int brightnessPercent,
            bool isBuiltin = false)
        {
            PeerProtocol::PeerDisplayDescriptor d{};
            d.displayKey = std::move(key);
            d.name = std::move(name);
            d.pnpId = std::move(pnp);
            d.serialNumber = serial;
            d.transportFamily = std::move(transport);
            d.isActive = active;
            d.isSmartMonitor = isSmart;
            d.smartMonitorId = std::move(smartId);
            d.supportsDdcInput = supportsDdc;
            d.anchoredVcp60 = anchoredVcp60;
            d.brightnessPercent = brightnessPercent;
            d.isBuiltin = isBuiltin;
            d.pixelWidth = 3840;
            d.pixelHeight = 2160;
            d.orientedWidthMm = 597.0;
            d.orientedHeightMm = 336.0;
            return d;
        };

        auto findMonByKey = [](PhysicalTopology::ResolvedPhysicalTopology const& topo, std::string_view key)
            -> PhysicalTopology::ResolvedPhysicalMonitor const*
        {
            for (auto const& m : topo.monitors)
            {
                if (m.stableKey == key) return &m;
            }
            return nullptr;
        };

        // 2. Unpaired XMI27B3 MUST resolve to None + needsSmartPairing == true (never DDC/PeerDdc!)
        {
            PeerProtocol::PeerHostTopology winTopo{};
            winTopo.hostId = "win-1";
            winTopo.hostName = "PC";
            winTopo.os = "windows";
            winTopo.displays = {
                makeDesc("w-mi", "Redmi G Pro 27U", "XMI27B3", 9001u, "hdmi", true, true, "EA46C887", /*supportsDdc=*/true, 0x12, 80),
            };
            PeerProtocol::PeerHostTopology macTopo{};
            macTopo.hostId = "mac-1";
            macTopo.hostName = "Mac";
            macTopo.os = "macos";
            macTopo.displays = {
                makeDesc("m-mi", "Redmi G Pro 27U", "XMI27B3", 9001u, "dp", false, false, "", /*supportsDdc=*/true, 0x10, 45),
            };
            PeerProtocol::PhysicalTopologyConfig emptyCfg{};

            // Unpaired: neither in pairedSmartMonitorIds nor peer smartPortClaims
            auto unpaired = PhysicalTopology::ResolvePhysicalTopology(
                winTopo, macTopo, "win-1", "PC", "mac-1", "Mac", "macos", true, emptyCfg, "windows", {});
            EXPECT_EQ(unpaired.monitors.size(), 1u);
            EXPECT_EQ(unpaired.monitors[0].hardwareSwitchKind, HardwareSwitchKind::None);
            EXPECT_TRUE(unpaired.monitors[0].needsSmartPairing);
            // activeOnLocal == true -> remoteLight stays -1
            EXPECT_TRUE(unpaired.monitors[0].activeOnLocal);
            EXPECT_EQ(unpaired.monitors[0].remoteLight, -1);

            // Anchored VCP 0x60 labels synthesized: 0x12 -> "HDMI 2", 0x10 -> "DP 2"
            std::string winLabel, macLabel;
            for (auto const& p : unpaired.monitors[0].ports)
            {
                if (p.hostId == std::optional<std::string>("win-1")) winLabel = p.label;
                if (p.hostId == std::optional<std::string>("mac-1")) macLabel = p.label;
            }
            EXPECT_EQ(winLabel, "HDMI 2");
            EXPECT_EQ(macLabel, "DP 2");

            // Paired locally (lowercase input normalized) -> Smart + needsSmartPairing == false
            auto pairedLocal = PhysicalTopology::ResolvePhysicalTopology(
                winTopo, macTopo, "win-1", "PC", "mac-1", "Mac", "macos", false, emptyCfg, "windows", { "ea46c887" });
            EXPECT_EQ(pairedLocal.monitors.size(), 1u);
            EXPECT_EQ(pairedLocal.monitors[0].hardwareSwitchKind, HardwareSwitchKind::Smart);
            EXPECT_TRUE(!pairedLocal.monitors[0].needsSmartPairing);

            // Paired via peer smartPortClaims when peerOnline == true -> Smart; when peerOnline == false -> None + needsSmartPairing
            macTopo.smartPortClaims.push_back(PeerProtocol::PeerSmartPortClaim{ "EA46C887", 29, "mac", false });
            auto pairedPeerOnline = PhysicalTopology::ResolvePhysicalTopology(
                winTopo, macTopo, "win-1", "PC", "mac-1", "Mac", "macos", true, emptyCfg, "windows", {});
            EXPECT_EQ(pairedPeerOnline.monitors[0].hardwareSwitchKind, HardwareSwitchKind::Smart);
            EXPECT_TRUE(!pairedPeerOnline.monitors[0].needsSmartPairing);

            auto pairedPeerOffline = PhysicalTopology::ResolvePhysicalTopology(
                winTopo, macTopo, "win-1", "PC", "mac-1", "Mac", "macos", false, emptyCfg, "windows", {});
            EXPECT_EQ(pairedPeerOffline.monitors[0].hardwareSwitchKind, HardwareSwitchKind::None);
            EXPECT_TRUE(pairedPeerOffline.monitors[0].needsSmartPairing);
        }

        // 3. DDC / PeerDdc / None + remoteLight propagation + persisted confirmed vs unconfirmed anchoredVcp60 labels
        {
            PeerProtocol::PeerHostTopology winTopo{};
            winTopo.hostId = "win-1";
            winTopo.hostName = "PC";
            winTopo.os = "windows";
            winTopo.displays = {
                // Local active DDC monitor (merged with inactive peer)
                makeDesc("w-ddc", "Dell U2723QE", "DEL4192", 1001u, "hdmi", true, false, "", true, 0x11, 70),
                // Local inactive, peer active DDC monitor -> PeerDdc + remoteLight = 64
                makeDesc("w-peerddc", "LG UltraFine", "GSM5B09", 2002u, "dp", false, false, "", true, 0x0F, 30),
                // Local & peer both active, non-DDC -> None + needsSmartPairing == false
                makeDesc("w-noddc", "Generic Monitor", "AOC2701", 3003u, "hdmi", true, false, "", false, 0x1B, 55),
                // Builtin -> always None + label "内置" (ignores anchoredVcp60)
                makeDesc("w-builtin", "Laptop", "BOE0123", 0u, "dp", true, false, "", true, 0x0F, 90, /*isBuiltin=*/true),
            };
            PeerProtocol::PeerHostTopology macTopo{};
            macTopo.hostId = "mac-1";
            macTopo.hostName = "Mac";
            macTopo.os = "macos";
            macTopo.displays = {
                makeDesc("m-ddc", "Dell U2723QE", "DEL4192", 1001u, "dp", false, false, "", true, 0x10, 42),
                makeDesc("m-peerddc", "LG UltraFine", "GSM5B09", 2002u, "hdmi", true, false, "", true, 0x12, 64),
                makeDesc("m-noddc", "Generic Monitor", "AOC2701", 3003u, "dp", true, false, "", false, 0x00, 88),
                // Standalone peer display with brightnessPercent = 77 -> remoteLight = 77
                makeDesc("m-solo", "MacBook Built-in", "APP9001", 0u, "", true, false, "", false, 0x00, 77, /*isBuiltin=*/true),
            };

            // Persisted unconfirmed generic label "HDMI" vs confirmed label "HDMI" on standalone/merged
            PeerProtocol::PhysicalTopologyConfig cfg{};
            PeerProtocol::PhysicalMergedGroup grp{};
            grp.groupId = "g-peerddc";
            grp.endpointKeys = { "mac-1|m-peerddc", "win-1|w-peerddc" };
            grp.activePortId = "det:mac-1|m-peerddc";
            PeerProtocol::PhysicalPortEntry pWin{};
            pWin.portId = "det:win-1|w-peerddc";
            pWin.kind = "dp";
            pWin.label = "DP"; // generic + confirmed == false -> should auto-upgrade to "DP 1" (0x0F)
            pWin.hostId = "win-1";
            pWin.endpointKey = "win-1|w-peerddc";
            pWin.confirmed = false;
            pWin.detected = true;
            PeerProtocol::PhysicalPortEntry pMac{};
            pMac.portId = "det:mac-1|m-peerddc";
            pMac.kind = "hdmi";
            pMac.label = "HDMI"; // generic + confirmed == true -> MUST NOT overwrite
            pMac.hostId = "mac-1";
            pMac.endpointKey = "mac-1|m-peerddc";
            pMac.confirmed = true;
            pMac.detected = true;
            grp.ports = { pWin, pMac };
            cfg.mergedGroups.push_back(grp);

            auto res = PhysicalTopology::ResolvePhysicalTopology(
                winTopo, macTopo, "win-1", "PC", "mac-1", "Mac", "macos", true, cfg, "windows", {});

            // Check Dell -> Ddc, activeOnLocal == true, remoteLight == -1, labels HDMI 1 / DP 2
            auto const* dell = findMonByKey(res, "hard:mac-1|m-ddc+win-1|w-ddc");
            EXPECT_TRUE(dell != nullptr);
            EXPECT_EQ(dell->hardwareSwitchKind, HardwareSwitchKind::Ddc);
            EXPECT_TRUE(!dell->needsSmartPairing);
            EXPECT_TRUE(dell->activeOnLocal);
            EXPECT_EQ(dell->remoteLight, -1);
            for (auto const& p : dell->ports)
            {
                if (p.hostId == std::optional<std::string>("win-1")) EXPECT_EQ(p.label, "HDMI 1");
                if (p.hostId == std::optional<std::string>("mac-1")) EXPECT_EQ(p.label, "DP 2");
            }

            // Check LG -> PeerDdc, activeOnLocal == false, remoteLight == 64
            // Unconfirmed generic "DP" upgraded to "DP 1"; confirmed "HDMI" preserved
            auto const* lg = findMonByKey(res, "grp:g-peerddc");
            EXPECT_TRUE(lg != nullptr);
            EXPECT_EQ(lg->hardwareSwitchKind, HardwareSwitchKind::PeerDdc);
            EXPECT_TRUE(!lg->needsSmartPairing);
            EXPECT_TRUE(!lg->activeOnLocal);
            EXPECT_EQ(lg->remoteLight, 64);
            for (auto const& p : lg->ports)
            {
                if (p.portId == "det:win-1|w-peerddc") EXPECT_EQ(p.label, "DP 1");
                if (p.portId == "det:mac-1|m-peerddc") EXPECT_EQ(p.label, "HDMI");
            }

            // Check Generic -> None, needsSmartPairing == false, 0x1B -> "USB-C" & kind "usbc"
            auto const* aoc = findMonByKey(res, "hard:mac-1|m-noddc+win-1|w-noddc");
            EXPECT_TRUE(aoc != nullptr);
            EXPECT_EQ(aoc->hardwareSwitchKind, HardwareSwitchKind::None);
            EXPECT_TRUE(!aoc->needsSmartPairing);
            for (auto const& p : aoc->ports)
            {
                if (p.hostId == std::optional<std::string>("win-1"))
                {
                    EXPECT_EQ(p.label, "USB-C");
                    EXPECT_EQ(p.kind, "usbc");
                }
            }

            // Check local builtin -> None, label "内置", remoteLight == -1
            auto const* winBuiltin = findMonByKey(res, "ep:win-1|w-builtin");
            EXPECT_TRUE(winBuiltin != nullptr);
            EXPECT_EQ(winBuiltin->hardwareSwitchKind, HardwareSwitchKind::None);
            EXPECT_TRUE(!winBuiltin->needsSmartPairing);
            EXPECT_EQ(winBuiltin->remoteLight, -1);
            EXPECT_EQ(winBuiltin->ports[0].label, "\xE5\x86\x85\xE7\xBD\xAE");

            // Check peer standalone builtin -> None, activeOnLocal == false, remoteLight == 77
            auto const* macSolo = findMonByKey(res, "ep:mac-1|m-solo");
            EXPECT_TRUE(macSolo != nullptr);
            EXPECT_EQ(macSolo->hardwareSwitchKind, HardwareSwitchKind::None);
            EXPECT_TRUE(!macSolo->activeOnLocal);
            EXPECT_EQ(macSolo->remoteLight, 77);

            // When peer goes offline: PeerDdc -> None and remoteLight -> -1
            auto resOffline = PhysicalTopology::ResolvePhysicalTopology(
                winTopo, macTopo, "win-1", "PC", "mac-1", "Mac", "macos", false, cfg, "windows", {});
            auto const* lgOff = findMonByKey(resOffline, "grp:g-peerddc");
            EXPECT_TRUE(lgOff != nullptr);
            EXPECT_EQ(lgOff->hardwareSwitchKind, HardwareSwitchKind::None);
            EXPECT_EQ(lgOff->remoteLight, -1);
            auto const* macSoloOff = findMonByKey(resOffline, "ep:mac-1|m-solo");
            EXPECT_TRUE(macSoloOff != nullptr);
            EXPECT_EQ(macSoloOff->remoteLight, -1);
        }

        // 4. EvaluateActivatePortGuardAndRollback NEVER rejects or rolls back on osSoftDisconnectProtected
        {
            PeerProtocol::PhysicalTopologyConfig prevCfg{};
            prevCfg.revision = 10u;
            prevCfg.updatedAtMs = 5000;
            prevCfg.originHostId = "win-1";
            PeerProtocol::PhysicalTopologyConfig nextCfg = prevCfg;
            nextCfg.revision = 11u;
            nextCfg.updatedAtMs = 5010;

            for (bool hw : { false, true })
            {
                for (bool prot : { false, true })
                {
                    for (bool localInit : { false, true })
                    {
                        auto dec = PhysicalTopology::EvaluateActivatePortGuardAndRollback(
                            prevCfg, nextCfg, "win-1", 5020, hw, prot, localInit, 9u);
                        EXPECT_TRUE(!dec.shouldRollback);
                        EXPECT_TRUE(!dec.shouldReturnProtected);
                        EXPECT_TRUE(!dec.rollbackConfig.has_value());
                        EXPECT_EQ(dec.nextLastReconciledRevision, 11u);
                    }
                }
            }
        }

        // 5. CanExecuteOsSoftDisconnectForSwitch exhaustive red-line matrix (P0-1: !localInit only Smart)
        {
            HardwareSwitchKind const allKinds[] = {
                HardwareSwitchKind::None,
                HardwareSwitchKind::Smart,
                HardwareSwitchKind::Ddc,
                HardwareSwitchKind::PeerDdc,
            };
            for (bool hwSwitched : { false, true })
            {
                for (bool localInit : { false, true })
                {
                    for (HardwareSwitchKind kind : allKinds)
                    {
                        for (bool manualOnly : { false, true })
                        {
                            bool const allowed = PhysicalTopology::CanExecuteOsSoftDisconnectForSwitch(
                                hwSwitched, localInit, kind, manualOnly);
                            if (manualOnly)
                            {
                                EXPECT_TRUE(!allowed);
                            }
                            else if (localInit)
                            {
                                EXPECT_EQ(allowed, hwSwitched);
                            }
                            else
                            {
                                EXPECT_EQ(allowed, kind == HardwareSwitchKind::Smart);
                            }
                        }
                    }
                }
            }
            // Explicit sanity checks for P0-1 DDC / PeerDdc / Smart remote 0x11 behavior
            EXPECT_TRUE(!PhysicalTopology::CanExecuteOsSoftDisconnectForSwitch(false, false, HardwareSwitchKind::Ddc, false));
            EXPECT_TRUE(!PhysicalTopology::CanExecuteOsSoftDisconnectForSwitch(true, false, HardwareSwitchKind::Ddc, false));
            EXPECT_TRUE(!PhysicalTopology::CanExecuteOsSoftDisconnectForSwitch(false, false, HardwareSwitchKind::PeerDdc, false));
            EXPECT_TRUE(PhysicalTopology::CanExecuteOsSoftDisconnectForSwitch(false, false, HardwareSwitchKind::Smart, false));
            EXPECT_TRUE(!PhysicalTopology::CanExecuteOsSoftDisconnectForSwitch(true, true, HardwareSwitchKind::Smart, true));
        }

        // 6. PhysicalTopologyConfig::manualAttributionOnly JSON omit-when-false / serialize-when-true / null & legacy parse
        {
            PeerProtocol::PhysicalTopologyConfig cfgFalse{};
            cfgFalse.revision = 4u;
            cfgFalse.updatedAtMs = 123456;
            cfgFalse.originHostId = "win-1";
            cfgFalse.manualAttributionOnly = false;
            std::string const jsonFalse = PeerProtocol::SerializePhysicalTopologyConfig(cfgFalse);
            EXPECT_TRUE(jsonFalse.find("manualAttributionOnly") == std::string::npos);
            auto parsedFalse = PeerProtocol::ParsePhysicalTopologyConfig(jsonFalse);
            EXPECT_TRUE(parsedFalse.has_value());
            EXPECT_TRUE(!parsedFalse->manualAttributionOnly);
            EXPECT_EQ(*parsedFalse, cfgFalse);

            PeerProtocol::PhysicalTopologyConfig cfgTrue = cfgFalse;
            cfgTrue.manualAttributionOnly = true;
            EXPECT_TRUE(!(cfgTrue == cfgFalse));
            std::string const jsonTrue = PeerProtocol::SerializePhysicalTopologyConfig(cfgTrue);
            EXPECT_TRUE(jsonTrue.find("\"manualAttributionOnly\":true") != std::string::npos);
            auto parsedTrue = PeerProtocol::ParsePhysicalTopologyConfig(jsonTrue);
            EXPECT_TRUE(parsedTrue.has_value());
            EXPECT_TRUE(parsedTrue->manualAttributionOnly);
            EXPECT_EQ(*parsedTrue, cfgTrue);

            // Null / legacy missing field -> false
            auto parsedNull = PeerProtocol::ParsePhysicalTopologyConfig(
                R"({"revision":5,"updatedAtMs":200,"originHostId":"mac-1","mergedGroups":[],"standaloneOverrides":[],"splitPairs":[],"manualAttributionOnly":null})");
            EXPECT_TRUE(parsedNull.has_value());
            EXPECT_TRUE(!parsedNull->manualAttributionOnly);

            // Round-trip inside 0x11 UnifiedWorkspaceLayout
            PeerProtocol::UnifiedWorkspaceLayout layout{};
            layout.updatedAtMs = 999999;
            layout.updatedByHostId = "win-1";
            layout.physicalTopology = cfgTrue;
            std::string const layoutJson = PeerProtocol::SerializeUnifiedWorkspaceLayout(layout);
            EXPECT_TRUE(layoutJson.find("\"manualAttributionOnly\":true") != std::string::npos);
            auto parsedLayout = PeerProtocol::ParseUnifiedWorkspaceLayout(layoutJson);
            EXPECT_TRUE(parsedLayout.has_value() && parsedLayout->physicalTopology.has_value());
            EXPECT_TRUE(parsedLayout->physicalTopology->manualAttributionOnly);
        }

        // 7. ActivatePort(..., manualAttributionOnly=true) & automatic reset on all subsequent mutations
        {
            PeerProtocol::PeerHostTopology winTopo{};
            winTopo.hostId = "win-1";
            winTopo.hostName = "PC";
            winTopo.os = "windows";
            winTopo.displays = {
                makeDesc("w-m1", "Dell U2723QE", "DEL4192", 7777u, "hdmi", true, false, "", true, 0x11, 70),
            };
            PeerProtocol::PeerHostTopology macTopo{};
            macTopo.hostId = "mac-1";
            macTopo.hostName = "Mac";
            macTopo.os = "macos";
            macTopo.displays = {
                makeDesc("m-m1", "Dell U2723QE", "DEL4192", 7777u, "dp", false, false, "", true, 0x10, 50),
            };

            PeerProtocol::PhysicalTopologyConfig cfg{};
            auto resolved0 = PhysicalTopology::ResolvePhysicalTopology(
                winTopo, macTopo, "win-1", "PC", "mac-1", "Mac", "macos", true, cfg, "windows");
            EXPECT_EQ(resolved0.monitors.size(), 1u);
            std::string macPortId;
            std::string winPortId;
            for (auto const& p : resolved0.monitors[0].ports)
            {
                if (p.hostId == std::optional<std::string>("mac-1")) macPortId = p.portId;
                if (p.hostId == std::optional<std::string>("win-1")) winPortId = p.portId;
            }
            EXPECT_TRUE(!macPortId.empty() && !winPortId.empty());

            // mode == 2 (manualAttributionOnly = true) sets flag
            auto manualAct = PhysicalTopology::ActivatePort(
                resolved0.monitors[0].stableKey, macPortId, cfg, resolved0, "win-1", 1000, /*manualAttributionOnly=*/true);
            EXPECT_TRUE(manualAct.has_value());
            EXPECT_TRUE(manualAct->config.manualAttributionOnly);

            // Subsequent normal ActivatePort (default false) resets flag
            auto resolved1 = PhysicalTopology::ResolvePhysicalTopology(
                winTopo, macTopo, "win-1", "PC", "mac-1", "Mac", "macos", true, manualAct->config, "windows");
            auto normalAct = PhysicalTopology::ActivatePort(
                resolved1.monitors[0].stableKey, winPortId, manualAct->config, resolved1, "win-1", 1100);
            EXPECT_TRUE(normalAct.has_value());
            EXPECT_TRUE(!normalAct->config.manualAttributionOnly);

            // SetPortLabel / AddManualPort / WirePort / SplitGroup / SyncManualDisplayToggle / Rollback all reset flag
            auto manualAgain = PhysicalTopology::ActivatePort(
                resolved1.monitors[0].stableKey, macPortId, normalAct->config, resolved1, "win-1", 1200, true);
            EXPECT_TRUE(manualAgain.has_value() && manualAgain->config.manualAttributionOnly);

            auto resolved2 = PhysicalTopology::ResolvePhysicalTopology(
                winTopo, macTopo, "win-1", "PC", "mac-1", "Mac", "macos", true, manualAgain->config, "windows");
            auto labeled = PhysicalTopology::SetPortLabel(
                resolved2.monitors[0].stableKey, winPortId, "HDMI 1", manualAgain->config, resolved2, "win-1", 1300);
            EXPECT_TRUE(labeled.has_value() && !labeled->manualAttributionOnly);

            auto added = PhysicalTopology::AddManualPort(
                resolved2.monitors[0].stableKey, 3u, manualAgain->config, resolved2, "win-1", 1350);
            EXPECT_TRUE(added.has_value() && !added->manualAttributionOnly);

            auto wired = PhysicalTopology::WirePort(
                resolved2.monitors[0].stableKey, macPortId, 1u, manualAgain->config, resolved2, "win-1", 1360);
            EXPECT_TRUE(wired.has_value() && !wired->manualAttributionOnly);

            auto split = PhysicalTopology::SplitGroup(
                resolved2.monitors[0].stableKey, manualAgain->config, resolved2, "win-1", 1370);
            EXPECT_TRUE(split.has_value() && !split->manualAttributionOnly);

            auto toggled = PhysicalTopology::SyncManualDisplayToggle(
                "win-1", "w-m1", true, manualAgain->config, winTopo, macTopo, 1380);
            EXPECT_TRUE(toggled.has_value() && !toggled->config.manualAttributionOnly);

            auto rollback = PhysicalTopology::BuildAntiHeadlessRollbackConfig(
                manualAgain->config, normalAct->config, "win-1", 1390);
            EXPECT_TRUE(!rollback.manualAttributionOnly);
        }

        // 8. P1-1: Wireless-ADB-only smart monitor (empty smartMonitorId / bleDeviceId) resolved via pairedSmartLocalDisplayKeys
        {
            PeerProtocol::PeerHostTopology winTopo{};
            winTopo.hostId = "win-1";
            winTopo.hostName = "PC";
            winTopo.os = "windows";
            winTopo.displays = {
                makeDesc("MONITOR\\XMI27B3\\{4D36E96E}\\0001", "Redmi G Pro 27U", "XMI27B3", 8080u, "hdmi", true, /*isSmart=*/true, /*smartId=*/"", /*supportsDdc=*/true, 0x12, 80),
            };
            PeerProtocol::PeerHostTopology macTopo{};
            macTopo.hostId = "mac-1";
            macTopo.hostName = "Mac";
            macTopo.os = "macos";
            macTopo.displays = {
                makeDesc("m-adb-only", "Redmi G Pro 27U", "XMI27B3", 8080u, "dp", false, /*isSmart=*/false, /*smartId=*/"", /*supportsDdc=*/true, 0x10, 45),
            };
            PeerProtocol::PhysicalTopologyConfig emptyCfg{};

            // Without pairedSmartLocalDisplayKeys -> None + needsSmartPairing == true
            auto withoutKeys = PhysicalTopology::ResolvePhysicalTopology(
                winTopo, macTopo, "win-1", "PC", "mac-1", "Mac", "macos", true, emptyCfg, "windows", {}, {});
            EXPECT_EQ(withoutKeys.monitors.size(), 1u);
            EXPECT_EQ(withoutKeys.monitors[0].hardwareSwitchKind, HardwareSwitchKind::None);
            EXPECT_TRUE(withoutKeys.monitors[0].needsSmartPairing);

            // With peer-only key -> still None + needsSmartPairing == true (must only match ep.isLocal)
            auto withPeerKeyOnly = PhysicalTopology::ResolvePhysicalTopology(
                winTopo, macTopo, "win-1", "PC", "mac-1", "Mac", "macos", true, emptyCfg, "windows", {}, { "m-adb-only" });
            EXPECT_EQ(withPeerKeyOnly.monitors[0].hardwareSwitchKind, HardwareSwitchKind::None);
            EXPECT_TRUE(withPeerKeyOnly.monitors[0].needsSmartPairing);

            // With normalized/trimmed lowercase local display key -> Smart + needsSmartPairing == false
            auto withLocalKey = PhysicalTopology::ResolvePhysicalTopology(
                winTopo, macTopo, "win-1", "PC", "mac-1", "Mac", "macos", true, emptyCfg, "windows", {},
                { "  monitor\\xmi27b3\\{4d36e96e}\\0001  " });
            EXPECT_EQ(withLocalKey.monitors.size(), 1u);
            EXPECT_EQ(withLocalKey.monitors[0].hardwareSwitchKind, HardwareSwitchKind::Smart);
            EXPECT_TRUE(!withLocalKey.monitors[0].needsSmartPairing);
        }
    }

    // 3.5 Strict display custody: Layer-2 (mode) fields on UnifiedDisplayOriginMm — wire round-trip + legacy compat
    void TestOriginLayer2WireRoundTripAndLegacyCompat()
    {
        PeerProtocol::UnifiedDisplayOriginMm full{ 12.5, -30.25, 1234, 597.0, 336.0, 90 };
        full.logicalWidth = 1080;
        full.logicalHeight = 1920;
        full.pixelWidth = 2160;
        full.pixelHeight = 3840;
        full.preferHiDPI = 1;
        full.refreshRateHz = 160;
        auto const parsed = PeerProtocol::ParseUnifiedDisplayOriginMm(PeerProtocol::ToJson(full));
        EXPECT_TRUE(parsed.has_value());
        EXPECT_TRUE(*parsed == full);

        // preferHiDPI tri-state: 0 survives, -1 omitted
        PeerProtocol::UnifiedDisplayOriginMm soft = full;
        soft.preferHiDPI = 0;
        auto const softParsed = PeerProtocol::ParseUnifiedDisplayOriginMm(PeerProtocol::ToJson(soft));
        EXPECT_TRUE(softParsed.has_value());
        EXPECT_EQ(softParsed->preferHiDPI, 0);

        // omitted when unset
        PeerProtocol::UnifiedDisplayOriginMm plain{ 1.0, 2.0, 3, 600.0, 340.0, 0 };
        std::string const plainJson = PeerProtocol::Json::Stringify(PeerProtocol::ToJson(plain));
        EXPECT_TRUE(plainJson.find("logicalWidth") == std::string::npos);
        EXPECT_TRUE(plainJson.find("logicalHeight") == std::string::npos);
        EXPECT_TRUE(plainJson.find("pixelWidth") == std::string::npos);
        EXPECT_TRUE(plainJson.find("pixelHeight") == std::string::npos);
        EXPECT_TRUE(plainJson.find("preferHiDPI") == std::string::npos);
        EXPECT_TRUE(plainJson.find("refreshRateHz") == std::string::npos);
        std::string const fullJson = PeerProtocol::Json::Stringify(PeerProtocol::ToJson(full));
        EXPECT_TRUE(fullJson.find("\"preferHiDPI\":true") != std::string::npos);
        EXPECT_TRUE(fullJson.find("\"refreshRateHz\":160") != std::string::npos);

        // legacy peer JSON (no Layer-2 keys) parses with unset defaults
        auto legacyRoot = PeerProtocol::Json::Parse(
            R"({"xMm":1,"yMm":2,"updatedAtMs":5,"widthMm":600,"heightMm":340,"rotationDegrees":90})");
        EXPECT_TRUE(legacyRoot.has_value());
        auto const legacy = PeerProtocol::ParseUnifiedDisplayOriginMm(*legacyRoot);
        EXPECT_TRUE(legacy.has_value());
        EXPECT_EQ(legacy->rotationDegrees, 90);
        EXPECT_EQ(legacy->logicalWidth, 0);
        EXPECT_EQ(legacy->pixelHeight, 0);
        EXPECT_EQ(legacy->preferHiDPI, -1);
        EXPECT_EQ(legacy->refreshRateHz, 0);

        // invalid Layer-2 values are ignored
        auto badRoot = PeerProtocol::Json::Parse(
            R"({"xMm":1,"yMm":2,"logicalWidth":-5,"pixelWidth":0,"refreshRateHz":"fast","preferHiDPI":3})");
        EXPECT_TRUE(badRoot.has_value());
        auto const bad = PeerProtocol::ParseUnifiedDisplayOriginMm(*badRoot);
        EXPECT_TRUE(bad.has_value());
        EXPECT_EQ(bad->logicalWidth, 0);
        EXPECT_EQ(bad->pixelWidth, 0);
        EXPECT_EQ(bad->refreshRateHz, 0);
        EXPECT_EQ(bad->preferHiDPI, -1);

        // full 0x11 layout round trip keeps Layer-2 through canonicalOrigins
        PeerProtocol::UnifiedWorkspaceLayout layout{};
        layout.updatedAtMs = 2000;
        layout.updatedByHostId = "win-1";
        PeerProtocol::UnifiedDisplayPlacement p{};
        p.hostId = "win-1";
        p.displayKey = "UID4354";
        layout.displays = { p };
        layout.canonicalOrigins = std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm>{};
        (*layout.canonicalOrigins)["win-1#UID4354"] = full;
        auto const relayout = PeerProtocol::ParseUnifiedWorkspaceLayout(PeerProtocol::SerializeUnifiedWorkspaceLayout(layout));
        EXPECT_TRUE(relayout.has_value() && relayout->canonicalOrigins.has_value());
        EXPECT_TRUE(relayout->canonicalOrigins->at("win-1#UID4354") == full);

        // rotation helpers
        EXPECT_TRUE(PeerProtocol::IsPortraitRotation(90) && PeerProtocol::IsPortraitRotation(270));
        EXPECT_TRUE(!PeerProtocol::IsPortraitRotation(0) && !PeerProtocol::IsPortraitRotation(180));
        EXPECT_TRUE(PeerProtocol::IsPortraitRotation(-90)); // normalizes to 270
        EXPECT_TRUE((PeerProtocol::AlignDimensionsToRotation(3840, 2160, 90) == std::pair<int, int>{ 2160, 3840 }));
        EXPECT_TRUE((PeerProtocol::AlignDimensionsToRotation(2160, 3840, 90) == std::pair<int, int>{ 2160, 3840 }));
        EXPECT_TRUE((PeerProtocol::AlignDimensionsToRotation(2160, 3840, 180) == std::pair<int, int>{ 3840, 2160 }));
        EXPECT_TRUE((PeerProtocol::AlignDimensionsToRotation(1000, 1000, 90) == std::pair<int, int>{ 1000, 1000 }));
        EXPECT_TRUE((PeerProtocol::AlignDimensionsToRotation(0, 10, 90) == std::pair<int, int>{ 0, 10 }));
        auto const mm = PeerProtocol::AlignPhysicalSizeToRotation(597.0, 336.0, 270);
        EXPECT_NEAR(mm.first, 336.0, 1e-9);
        EXPECT_NEAR(mm.second, 597.0, 1e-9);
    }

    PeerProtocol::PhysicalTopologyConfig MakeCustodyTopology()
    {
        PeerProtocol::PhysicalTopologyConfig cfg{};
        cfg.revision = 3;
        PeerProtocol::PhysicalMergedGroup g{};
        g.groupId = "g-monitor";
        g.endpointKeys = { "win-1|W1", "mac-1|M1" };
        cfg.mergedGroups = { g };
        return cfg;
    }

    // 3.6 mergedGroup strong consistency on authoritative write: rotation / physical size / center propagate,
    // sibling keeps its own mode (never mixes the active display's resolution / Hz) but transposes parity.
    void TestMergedGroupRotationConsistencyAuthoritativeWrite()
    {
        using PeerProtocol::UnifiedDisplayOriginMm;
        auto const topo = MakeCustodyTopology();
        std::unordered_map<std::string, UnifiedDisplayOriginMm> origins;
        UnifiedDisplayOriginMm winSib{ 0.0, 0.0, 100, 597.0, 336.0, 0 };
        winSib.logicalWidth = 3840;
        winSib.logicalHeight = 2160;
        winSib.pixelWidth = 3840;
        winSib.pixelHeight = 2160;
        winSib.preferHiDPI = 1;
        winSib.refreshRateHz = 160;
        origins["win-1#W1"] = winSib;
        UnifiedDisplayOriginMm macOwn{ 0.0, 0.0, 100, 600.0, 340.0, 0 };
        macOwn.pixelWidth = 2560;
        macOwn.pixelHeight = 1440;
        macOwn.refreshRateHz = 144;
        origins["mac-1#M1"] = macOwn;

        // mac (active) rotates 0 -> 90 and is moved; reports its own oriented size 340 x 600
        PeerProtocol::UnifiedWorkspaceLayout layout{};
        layout.updatedAtMs = 500;
        PeerProtocol::UnifiedDisplayPlacement d{};
        d.hostId = "mac-1";
        d.hostOs = "macos";
        d.displayKey = "M1";
        d.rotationDegrees = 90;
        d.widthMm = 340.0;
        d.heightMm = 600.0;
        d.xMm = 100.0;
        d.yMm = 50.0;
        layout.displays = { d };

        std::unordered_map<std::string, PeerProtocol::DisplayModeCustody> hints;
        PeerProtocol::DisplayModeCustody macMode{};
        macMode.pixelWidth = 2560; // reported in landscape on purpose; custody aligns it to portrait
        macMode.pixelHeight = 1440;
        macMode.refreshRateHz = 144;
        macMode.preferHiDPI = 0;
        hints["mac-1#M1"] = macMode;
        PeerProtocol::RecordAuthoritativeDisplayConstants(origins, layout, &topo, 500, &hints);

        auto const& mac = origins.at("mac-1#M1");
        EXPECT_EQ(mac.rotationDegrees, 90);
        EXPECT_EQ(mac.updatedAtMs, 500);
        EXPECT_EQ(mac.pixelWidth, 1440);
        EXPECT_EQ(mac.pixelHeight, 2560);
        EXPECT_EQ(mac.refreshRateHz, 144);
        EXPECT_EQ(mac.preferHiDPI, 0);

        auto const& sib = origins.at("win-1#W1");
        EXPECT_EQ(sib.rotationDegrees, 90);
        EXPECT_EQ(sib.updatedAtMs, 500);
        EXPECT_NEAR(sib.widthMm, 336.0, 1e-9); // physical size flipped for the new orientation
        EXPECT_NEAR(sib.heightMm, 597.0, 1e-9);
        EXPECT_NEAR(sib.xMm, 100.0 + (340.0 - 336.0) * 0.5, 0.06); // center aligned
        EXPECT_NEAR(sib.yMm, 50.0 + (600.0 - 597.0) * 0.5, 0.06);
        // sibling keeps its OWN mode, only transposed: 3840x2160 @ 160 -> 2160x3840 @ 160
        EXPECT_EQ(sib.pixelWidth, 2160);
        EXPECT_EQ(sib.pixelHeight, 3840);
        EXPECT_EQ(sib.logicalWidth, 2160);
        EXPECT_EQ(sib.logicalHeight, 3840);
        EXPECT_EQ(sib.refreshRateHz, 160);
        EXPECT_EQ(sib.preferHiDPI, 1);

        // rotate back 90 -> 0: sibling transposes back, still never adopts the peer's mode
        layout.updatedAtMs = 600;
        layout.displays[0].rotationDegrees = 0;
        layout.displays[0].widthMm = 600.0;
        layout.displays[0].heightMm = 340.0;
        hints["mac-1#M1"].pixelWidth = 1440;
        hints["mac-1#M1"].pixelHeight = 2560;
        PeerProtocol::RecordAuthoritativeDisplayConstants(origins, layout, &topo, 600, &hints);
        auto const& back = origins.at("win-1#W1");
        EXPECT_EQ(back.rotationDegrees, 0);
        EXPECT_EQ(back.pixelWidth, 3840);
        EXPECT_EQ(back.pixelHeight, 2160);
        EXPECT_EQ(back.refreshRateHz, 160);
        EXPECT_NEAR(back.widthMm, 597.0, 1e-9);
        EXPECT_EQ(origins.at("mac-1#M1").pixelWidth, 2560);

        // a later authoritative write without hints keeps the active display's previously custodied mode
        layout.updatedAtMs = 700;
        PeerProtocol::RecordAuthoritativeDisplayConstants(origins, layout, &topo, 700);
        EXPECT_EQ(origins.at("mac-1#M1").pixelWidth, 2560);
        EXPECT_EQ(origins.at("mac-1#M1").refreshRateHz, 144);
        EXPECT_EQ(origins.at("win-1#W1").refreshRateHz, 160);
    }

    // 3.7 inbound 0x11 (applyToSystem = false) LWW merge: newer endpoint rotation + center propagate to the older
    // sibling; carried-over local resolution is transposed to the winning rotation.
    void TestInboundMergePropagatesRotationAndTransposesCarriedMode()
    {
        using PeerProtocol::UnifiedDisplayOriginMm;
        auto const topo = MakeCustodyTopology();
        std::unordered_map<std::string, UnifiedDisplayOriginMm> local;
        UnifiedDisplayOriginMm win{ 0.0, 0.0, 100, 597.0, 336.0, 0 };
        win.pixelWidth = 3840;
        win.pixelHeight = 2160;
        win.logicalWidth = 1920;
        win.logicalHeight = 1080;
        win.refreshRateHz = 160;
        win.preferHiDPI = 1;
        local["win-1#W1"] = win;
        UnifiedDisplayOriginMm mac{ 0.0, 0.0, 100, 597.0, 336.0, 0 };
        mac.pixelWidth = 2560;
        mac.pixelHeight = 1440;
        mac.refreshRateHz = 144;
        local["mac-1#M1"] = mac;

        std::unordered_map<std::string, UnifiedDisplayOriginMm> incoming;
        // newer mac endpoint from a legacy peer: no Layer-2 fields at all
        incoming["mac-1#M1"] = UnifiedDisplayOriginMm{ 50.0, 60.0, 200, 336.0, 597.0, 90 };
        EXPECT_TRUE(PeerProtocol::MergeCanonicalDisplayOrigins(local, incoming, &topo));

        auto const& m = local.at("mac-1#M1");
        EXPECT_EQ(m.updatedAtMs, 200);
        EXPECT_EQ(m.rotationDegrees, 90);
        EXPECT_EQ(m.pixelWidth, 1440); // carried-over local mode transposed to the winning rotation
        EXPECT_EQ(m.pixelHeight, 2560);
        EXPECT_EQ(m.refreshRateHz, 144);

        auto const& w = local.at("win-1#W1");
        EXPECT_EQ(w.updatedAtMs, 200);
        EXPECT_EQ(w.rotationDegrees, 90);
        EXPECT_NEAR(w.widthMm, 336.0, 1e-9);
        EXPECT_NEAR(w.heightMm, 597.0, 1e-9);
        EXPECT_NEAR(w.xMm, 50.0, 0.06);
        EXPECT_NEAR(w.yMm, 60.0, 0.06);
        EXPECT_EQ(w.pixelWidth, 2160);
        EXPECT_EQ(w.pixelHeight, 3840);
        EXPECT_EQ(w.logicalWidth, 1080);
        EXPECT_EQ(w.logicalHeight, 1920);
        EXPECT_EQ(w.refreshRateHz, 160);
        EXPECT_EQ(w.preferHiDPI, 1);

        // idempotent: merging the same input again changes nothing
        EXPECT_TRUE(!PeerProtocol::MergeCanonicalDisplayOrigins(local, incoming, &topo));

        // newer incoming that DOES carry its own Layer-2 wins field-by-field
        std::unordered_map<std::string, UnifiedDisplayOriginMm> inc2;
        UnifiedDisplayOriginMm rich{ 50.0, 60.0, 300, 336.0, 597.0, 90 };
        rich.pixelWidth = 1080;
        rich.pixelHeight = 1920;
        rich.refreshRateHz = 75;
        inc2["mac-1#M1"] = rich;
        EXPECT_TRUE(PeerProtocol::MergeCanonicalDisplayOrigins(local, inc2, &topo));
        EXPECT_EQ(local.at("mac-1#M1").pixelWidth, 1080);
        EXPECT_EQ(local.at("mac-1#M1").refreshRateHz, 75);
        EXPECT_EQ(local.at("win-1#W1").refreshRateHz, 160); // sibling mode untouched
        EXPECT_EQ(local.at("win-1#W1").pixelWidth, 2160);

        // equal timestamp: keep local fields, only backfill missing Layer-2 aligned to local rotation
        std::unordered_map<std::string, UnifiedDisplayOriginMm> eq;
        UnifiedDisplayOriginMm same{ 999.0, 999.0, 300, 336.0, 597.0, 90 };
        same.logicalWidth = 1920; // landscape on the wire; local rotation is portrait -> 1080x1920
        same.logicalHeight = 1080;
        same.pixelWidth = 5;
        same.pixelHeight = 5;
        same.refreshRateHz = 30;
        eq["mac-1#M1"] = same;
        EXPECT_TRUE(PeerProtocol::MergeCanonicalDisplayOrigins(local, eq, &topo));
        EXPECT_EQ(local.at("mac-1#M1").pixelWidth, 1080);       // kept
        EXPECT_EQ(local.at("mac-1#M1").refreshRateHz, 75);      // kept
        EXPECT_NEAR(local.at("mac-1#M1").xMm, 50.0, 1e-9);      // position never moves on equal stamp
        EXPECT_EQ(local.at("mac-1#M1").logicalWidth, 1080);     // backfilled + transposed
        EXPECT_EQ(local.at("mac-1#M1").logicalHeight, 1920);
    }

    // 3.8 initial seeding with mode hints records native pixel resolution + highest Hz
    void TestInitialSeedingWithModeHints()
    {
        using PeerProtocol::UnifiedDisplayOriginMm;
        std::unordered_map<std::string, UnifiedDisplayOriginMm> origins;
        // legacy remembered entry without Layer-2 gets backfilled; stamp / geometry untouched
        origins["win-1#OLD"] = UnifiedDisplayOriginMm{ 7.0, 8.0, 42, 600.0, 340.0, 0 };

        PeerProtocol::UnifiedWorkspaceLayout layout{};
        layout.updatedAtMs = 900;
        PeerProtocol::UnifiedDisplayPlacement fresh{};
        fresh.hostId = "win-1";
        fresh.displayKey = "NEW";
        fresh.rotationDegrees = 90;
        fresh.widthMm = 336.0;
        fresh.heightMm = 597.0;
        fresh.xMm = 10.0;
        fresh.yMm = 20.0;
        PeerProtocol::UnifiedDisplayPlacement old{};
        old.hostId = "win-1";
        old.displayKey = "OLD";
        old.xMm = 999.0;
        layout.displays = { fresh, old };

        std::unordered_map<std::string, PeerProtocol::DisplayModeCustody> hints;
        PeerProtocol::DisplayModeCustody nativeMode{};
        nativeMode.pixelWidth = 3840;
        nativeMode.pixelHeight = 2160;
        nativeMode.refreshRateHz = 160;
        hints["win-1#NEW"] = nativeMode;
        hints["win-1#OLD"] = nativeMode;
        PeerProtocol::RecordInitialDisplayConstantsIfMissing(origins, layout, nullptr, &hints);

        auto const& seeded = origins.at("win-1#NEW");
        EXPECT_EQ(seeded.pixelWidth, 2160); // aligned to the portrait seed rotation
        EXPECT_EQ(seeded.pixelHeight, 3840);
        EXPECT_EQ(seeded.refreshRateHz, 160);
        EXPECT_EQ(seeded.rotationDegrees, 90);
        auto const& old2 = origins.at("win-1#OLD");
        EXPECT_NEAR(old2.xMm, 7.0, 1e-9);
        EXPECT_EQ(old2.updatedAtMs, 42);
        EXPECT_EQ(old2.pixelWidth, 3840);
        EXPECT_EQ(old2.refreshRateHz, 160);

        // without hints: legacy behaviour (no Layer-2 invented)
        std::unordered_map<std::string, UnifiedDisplayOriginMm> plain;
        PeerProtocol::RecordInitialDisplayConstantsIfMissing(plain, layout, nullptr);
        EXPECT_EQ(plain.at("win-1#NEW").pixelWidth, 0);
        EXPECT_EQ(plain.at("win-1#NEW").logicalWidth, 0);
        EXPECT_EQ(plain.at("win-1#NEW").refreshRateHz, 0);
    }

    void TestGhostDisplayKeyAndStatelessAnchoring()
    {
        // Ghost key helpers
        EXPECT_TRUE(PeerProtocol::IsInvalidDisplayKey(""));
        EXPECT_TRUE(PeerProtocol::IsInvalidDisplayKey("   \t"));
        EXPECT_TRUE(PeerProtocol::IsInvalidDisplayKey("00000000-0000-0000-0000-000000000000"));
        EXPECT_TRUE(PeerProtocol::IsInvalidDisplayKey("{00000000-0000-0000-0000-000000000000}"));
        EXPECT_TRUE(PeerProtocol::IsInvalidDisplayKey("0000:0000:00000000"));
        EXPECT_TRUE(!PeerProtocol::IsInvalidDisplayKey("E8A1B2C3-1234-5678-9ABC-DEF012345678"));
        EXPECT_TRUE(PeerProtocol::IsInvalidRememberedDisplayOriginKey("mac-host#00000000-0000-0000-0000-000000000000"));
        EXPECT_TRUE(PeerProtocol::IsInvalidRememberedDisplayOriginKey("win-host#0000:0000:00000000"));
        EXPECT_TRUE(PeerProtocol::IsInvalidRememberedDisplayOriginKey("#valid-key"));
        EXPECT_TRUE(PeerProtocol::IsInvalidRememberedDisplayOriginKey("no-hash"));
        EXPECT_TRUE(!PeerProtocol::IsInvalidRememberedDisplayOriginKey("mac-host#valid-key"));

        // Strip ghost entries from PeerLinkConfig & UnifiedWorkspaceLayout while keeping valid records
        std::string const rawCfg = R"({
            "v": 2,
            "localHostId": "win-1",
            "rememberedDisplayOrigins": {
                "mac-1#00000000-0000-0000-0000-000000000000": {"xMm": 10, "yMm": 20},
                "win-1#0000:0000:00000000": {"xMm": 30, "yMm": 40},
                "win-1#UID4354": {"xMm": 5, "yMm": 574.4, "widthMm": 340.2, "heightMm": 599.3, "rotationDegrees": 90, "updatedAtMs": 1000}
            },
            "unifiedLayout": {
                "displays": [
                    {"hostId": "mac-1", "displayKey": "{00000000-0000-0000-0000-000000000000}", "xMm": 0, "yMm": 0},
                    {"hostId": "win-1", "displayKey": "UID4354", "name": "0000:0000:00000000", "xMm": 5, "yMm": 574.4, "widthMm": 340.2, "heightMm": 599.3}
                ],
                "canonicalOrigins": {
                    "mac-1#00000000-0000-0000-0000-000000000000": {"xMm": 1, "yMm": 2},
                    "win-1#UID4354": {"xMm": 5, "yMm": 574.4, "widthMm": 340.2, "heightMm": 599.3, "rotationDegrees": 90}
                }
            }
        })";
        EXPECT_TRUE(PeerProtocol::HasInvalidDisplayKeysInPeerLinkConfigJson(rawCfg));
        auto parsed = PeerProtocol::ParsePeerLinkConfig(rawCfg);
        EXPECT_TRUE(parsed.has_value());
        EXPECT_EQ(parsed->rememberedDisplayOrigins.size(), 1u);
        EXPECT_EQ(parsed->unifiedLayout.displays.size(), 1u);
        EXPECT_TRUE(parsed->unifiedLayout.canonicalOrigins.has_value());
        EXPECT_EQ(parsed->unifiedLayout.canonicalOrigins->size(), 1u);
        std::string const cleanJson = PeerProtocol::SerializePeerLinkConfig(*parsed);
        EXPECT_TRUE(!PeerProtocol::HasInvalidDisplayKeysInPeerLinkConfigJson(cleanJson));

        // Merge & Record reject ghost keys and scrub pre-existing ghost keys
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> origins;
        origins["mac-1#00000000-0000-0000-0000-000000000000"] = { 1, 2, 100 };
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> incoming;
        incoming["win-1#0000:0000:00000000"] = { 3, 4, 200 };
        incoming["win-1#UID4354"] = { 5, 574.4, 200, 340.2, 599.3, 90 };
        EXPECT_TRUE(PeerProtocol::MergeCanonicalDisplayOrigins(origins, incoming));
        EXPECT_EQ(origins.size(), 1u);
        EXPECT_EQ(origins.count("win-1#UID4354"), 1u);

        // Stateless anchoring under mid-sequence 0x11 overwrite (RedMi portrait <-> 0 deg collapse)
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-1";
        winTopo.os = "windows";
        PeerProtocol::PeerDisplayDescriptor land{};
        land.displayKey = "UID4352";
        land.boundsW = 3840; land.boundsH = 2160; land.pixelWidth = 3840; land.pixelHeight = 2160;
        land.orientedWidthMm = 597.0; land.orientedHeightMm = 336.0; land.isActive = true; land.isPrimary = true;
        PeerProtocol::PeerDisplayDescriptor port90{};
        port90.displayKey = "UID4354";
        port90.boundsW = 2160; port90.boundsH = 3840; port90.pixelWidth = 2160; port90.pixelHeight = 3840;
        port90.rotationDegrees = 90; port90.orientedWidthMm = 340.2; port90.orientedHeightMm = 599.3; port90.isActive = true;
        PeerProtocol::PeerDisplayDescriptor port0 = port90;
        port0.boundsW = 3840; port0.boundsH = 2160; port0.pixelWidth = 3840; port0.pixelHeight = 2160;
        port0.rotationDegrees = 0; port0.orientedWidthMm = 598.4; port0.orientedHeightMm = 340.7;
        winTopo.displays = { land, port90 };
        winTopo.activeDisplayCount = 2;
        origins["win-1#UID4352"] = { 400.0, 0.0, 200, 597.0, 336.0, 0 };

        auto stale = PeerLayout::SynthesizeOrMergeUnifiedLayout(std::nullopt, winTopo, std::nullopt, 300, false, &origins, nullptr);
        for (auto& d : stale.displays)
        {
            if (d.displayKey == "UID4354")
            {
                d.xMm = 5.0; d.yMm = 574.4; d.widthMm = 598.4; d.heightMm = 340.7; d.rotationDegrees = 0;
            }
        }
        winTopo.displays = { land, port0 };
        auto collapsed = PeerLayout::SynthesizeOrMergeUnifiedLayout(stale, winTopo, std::nullopt, 310, false, &origins, nullptr);
        bool sawCollapsed = false;
        for (auto const& d : collapsed.displays)
        {
            if (d.displayKey == "UID4354")
            {
                sawCollapsed = true;
                EXPECT_NEAR(d.xMm, -124.1, 0.001);
                EXPECT_NEAR(d.yMm, 703.7, 0.001);
            }
        }
        EXPECT_TRUE(sawCollapsed);

        winTopo.displays = { land, port90 };
        auto recovered = PeerLayout::SynthesizeOrMergeUnifiedLayout(stale, winTopo, std::nullopt, 320, false, &origins, nullptr);
        bool sawRecovered = false;
        for (auto const& d : recovered.displays)
        {
            if (d.displayKey == "UID4354")
            {
                sawRecovered = true;
                EXPECT_NEAR(d.xMm, 5.0, 0.001);
                EXPECT_NEAR(d.yMm, 574.4, 0.001);
            }
        }
        EXPECT_TRUE(sawRecovered);
    }
} // namespace

int main()
{
    std::cout << "PeerLink Synergy v2 (Windows Portable Suite):\n";
    RunTest("MDP1 v2 UDP Discovery + MDH2 Probe/Connect Handshake + 0x03 Unpair", TestV2DiscoveryAndHandshakeCodecs);
    RunTest("12B Big-Endian Plaintext Binary Frame & Chunked Stream Decoder", TestPlaintextBinaryFrameStream);
    RunTest("CanonicalClock Calibration + UnifiedWorkspaceLayout Strict LWW", TestClockCalibrationAndUnifiedLayoutLww);
    RunTest("ProjectHostDisplaysToOsOrigins Ignoring Peer OS & Closing Sandwich Gap", TestProjectHostDisplaysToOsOriginsClosesSandwichGap);
    RunTest("OS-to-mm Edge-Preserving BFS & Shared Monitor Occupancy Dedup", TestOsBfsAndSharedMonitorOccupancyDedup);
    RunTest("Link-Local/RTT Hysteresis & Backward-Safe v1/v2 Config Round-Trip", TestLegacyCompatibilityAndNetworkUtilities);
    RunTest("KVM mouse speed: scale, marker, raw support, legacy, LWW", TestMouseSpeedNegotiation);
    RunTest("PeerHostTopology localTransport/localLinkLocal Round-Trip & Legacy JSON Compat", TestHostTopologyTransportFieldsCompat);
    RunTest("Remote SharedLayoutSync Merge Prunes Ghost Displays (XMI27B3 serial 0)", TestRemoteLayoutPrunesGhostDisplays);
    RunTest("EndpointSelector Keeps Beacon-Confirmed isWiredHint Against TCP Upserts", TestEndpointSelectorKeepsWiredHint);
    RunTest("Local Primary Disconnect/Reconnect Preserves 3-Screen Layout (refresh true/false)", TestLocalPrimaryDisconnectReconnectPreservesLayout);
    RunTest("Peer Clamshell Reopen Preserves Exact Relative Offset (Right & Left)", TestPeerClamshellReopenPreservesRelativeOffset);
    RunTest("PeerHostTopology advertisedEndpoints Round-Trip & Legacy JSON Compat", TestAdvertisedEndpointsRoundTripAndCompat);
    RunTest("Strict Medium Tiering: Healthy Wired Never Downgrades To Wi-Fi", TestStrictMediumTierNoDowngrade);
    RunTest("0x14 CalibrationStateSync JSON & 0x15 16B Big-Endian Exact Vector", TestCalibrationWireCodecsAndExactHexVectors);
    RunTest("4-Screen Full Seams & Red/Blue Complement Border Slicing", TestFourScreenFullSeamsAndComplementBorders);
    RunTest("ApplySeamTangentDelta + Overlap Push-Out + Mixed-DPI Projection & DPI Fallback", TestSeamTangentDeltaAndMixedDpiProjection);
    RunTest("Calibration Hotzone, Done-Pill Passthrough, Tangent Sign, Origin-Only DDC Fast Path & TrayProtocol POD", TestCalibrationHotzoneSignOriginFastPathAndTrayPod);
    RunTest("ProjectHostDisplaysToOsOrigins_CrossPpiMatchesMacEngine", TestProjectHostDisplaysToOsOriginsCrossPpiMatchesMacEngine);
    RunTest("ApplySeamTangentDelta_CrossHostRigidBodyPreservesIntraHostSpacing", TestApplySeamTangentDeltaCrossHostRigidBodyPreservesIntraHostSpacing);
    RunTest("SingleRootSeamSubtree_SandwichChainAndCycle", TestSingleRootSeamSubtreeSandwichChainAndCycle);
    RunTest("ScreenCalibrationHotzone_CompositeCoreRailAndHandle", TestScreenCalibrationHotzoneCompositeCoreRailAndHandle);
    RunTest("CalibrationSpotlight_PhysicalGap_Dpi_Clipping_Drag", TestCalibrationSpotlightGeometry);
    RunTest("SmartMonitorId JSON Codec & RememberedDisplayOrigins Persistence", TestSmartMonitorIdAndRememberedOriginsCodec);
    RunTest("Phantom Display Pruning (0 Active) + XMI27B3 SmartMonitorId Dedup + RememberedOrigins Restore", TestPhantomDisplayPruningSmartIdDedupAndRememberedOrigins);
    RunTest("OffHost Layout Guard Preserves Calibrated Peer & 3-Screen Round-Trip Seams", TestOffHostLayoutGuardPreservesCalibratedPeerAndThreeScreenRoundTrip);
    RunTest("Unpair Preserves Local Calibration, Homogeneous Seams, HiDPI SafeMmExtent & 16-Display Capacity", TestUnpairPreservesLocalCalibrationHomogeneousSeamsAndHidpiFallback);
    RunTest("PeerSmartPortClaim Wire Contract, Sorting/Dedup, Legacy Compat & Synthetic PortHostId", TestPeerSmartPortClaimsContract);
    RunTest("PortHostAttributionEngine + PeerSmartPortClaim Synthetic Lease & Orphan DP Unplug Exemption", TestPortHostAttributionWithPeerSmartPortClaimsAndOrphanExempt);
    RunTest("LocalSeamWarpEngine: Heterogeneous PPI >5%, Physical mm Mapping, Hysteresis & Soft KVM Suppression", TestLocalSeamWarpEngineAndHysteresisAndSoftKvmSuppression);
    RunTest("Sanitized DiagnosticReportBuilder: Completeness & Zero Privacy Leak Redaction", TestSanitizedDiagnosticReportBuilder);
    RunTest("0x16/0x17 DisplayBrightness Wire Codecs & PeerDisplayDescriptor::brightnessPercent", TestDisplayBrightnessWireCodecsAndDescriptorPercent);
    RunTest("PhysicalTopology HardwareSwitchKind, remoteLight, anchoredVcp60 Labels & SoftDisconnect Guards", TestPhysicalTopologySwitchKindRemoteLightAnchoredLabelsAndGuards);
    RunTest("Ghost DisplayKey Sanitization & Stateless Authoritative Anchoring", TestGhostDisplayKeyAndStatelessAnchoring);
    RunTest("Strict Custody: Origin Layer-2 Mode Fields Wire Round-Trip + Legacy Compat + Rotation Helpers", TestOriginLayer2WireRoundTripAndLegacyCompat);
    RunTest("Strict Custody: mergedGroup Rotation Consistency on Authoritative Write (sibling mode preserved + transposed)", TestMergedGroupRotationConsistencyAuthoritativeWrite);
    RunTest("Strict Custody: Inbound 0x11 Merge Propagates Rotation/Center and Transposes Carried Mode", TestInboundMergePropagatesRotationAndTransposesCarriedMode);
    RunTest("Strict Custody: Initial Seeding With Mode Hints Records Native Resolution + Highest Hz", TestInitialSeedingWithModeHints);

    std::cout << "\n结果: " << g_passed << "/" << (g_passed + g_failed) << " 通过\n";
    return g_failed == 0 ? 0 : 1;
}
