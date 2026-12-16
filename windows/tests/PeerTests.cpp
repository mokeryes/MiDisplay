#include "LanScanner.h"
#include "PeerLayout.h"
#include "PeerProtocol.h"
#include "SystemDisplay.h"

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
        // 且按比例垂直偏移: rawY = round((-100 / 200) * 1080) = -540，在允许重叠区间 [-2496, 1016] 内
        EXPECT_EQ(projected[1].displayKey, "win-portrait");
        EXPECT_EQ(projected[1].osX, 1920);
        EXPECT_EQ(projected[1].osY, -540);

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
        // yMm = 20 + (-540 / 1080) * 194 = 20 - 97 = -77
        EXPECT_NEAR(mmPlacements[1].yMm, -77.0, 0.01);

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
            EXPECT_NEAR(priAfterRe->yMm, 194.0, 0.1);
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
        EXPECT_NEAR(macBuiltinRe->yMm, 139.6, 0.1);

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
        EXPECT_NEAR(macBuiltinLeft->yMm, 139.9, 0.1);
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
    RunTest("PeerHostTopology localTransport/localLinkLocal Round-Trip & Legacy JSON Compat", TestHostTopologyTransportFieldsCompat);
    RunTest("Remote SharedLayoutSync Merge Prunes Ghost Displays (XMI27B3 serial 0)", TestRemoteLayoutPrunesGhostDisplays);
    RunTest("EndpointSelector Keeps Beacon-Confirmed isWiredHint Against TCP Upserts", TestEndpointSelectorKeepsWiredHint);
    RunTest("Local Primary Disconnect/Reconnect Preserves 3-Screen Layout (refresh true/false)", TestLocalPrimaryDisconnectReconnectPreservesLayout);
    RunTest("Peer Clamshell Reopen Preserves Exact Relative Offset (Right & Left)", TestPeerClamshellReopenPreservesRelativeOffset);
    RunTest("PeerHostTopology advertisedEndpoints Round-Trip & Legacy JSON Compat", TestAdvertisedEndpointsRoundTripAndCompat);
    RunTest("Strict Medium Tiering: Healthy Wired Never Downgrades To Wi-Fi", TestStrictMediumTierNoDowngrade);

    std::cout << "\n结果: " << g_passed << "/" << (g_passed + g_failed) << " 通过\n";
    return g_failed == 0 ? 0 : 1;
}
