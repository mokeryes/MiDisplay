#include "LanScanner.h"
#include "PeerCrypto.h"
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

    // 1. Wire Contract Section 2.5 强制黄金测试向量 + BCrypt 小端翻转 + ECDSA 64B 签名验签
    void TestGroundTruthCryptoVector()
    {
        auto privA = PeerProtocol::HexToFixedBytes<32>(
            "c9afa9d845ba75166b5c215767b1d6934e50c3db36e89b127b8a622b120f6721");
        auto pubA = PeerProtocol::HexToFixedBytes<65>(
            "0460fed4ba255a9d31c961eb74c6356d68c049b8923b61fa6ce669622e60f29fb67903fe1008b8bc99a41ae9e95628bc64f2f1b20c2d7e9f5177a3c294d4462299");
        auto privB = PeerProtocol::HexToFixedBytes<32>(
            "d65a35e08177829024188b8730350c2b48c01d5b8e2f6a2068c89b1031d37162");
        auto pubB = PeerProtocol::HexToFixedBytes<65>(
            "047285a32f877bbeac6a57b9b2f0b1fb5b828448d1a6f9cd40bf90c292d81fa7709772004bc97d336b146c3730f96f8559fb34874812a22dfc7a487bdecbf41a36");
        EXPECT_TRUE(privA.has_value() && pubA.has_value() && privB.has_value() && pubB.has_value());

        // 验证 BCRYPT_ECCPUBLIC_BLOB <-> 65B ANSI X9.63 无损往返
        auto bcryptPubBlob = PeerProtocol::X963ToEccPublicBlob(*pubA, PeerProtocol::kBcryptEcdhPublicP256Magic);
        EXPECT_TRUE(bcryptPubBlob.has_value());
        EXPECT_EQ(PeerProtocol::ReadLe32(bcryptPubBlob->data()), PeerProtocol::kBcryptEcdhPublicP256Magic);
        EXPECT_EQ(PeerProtocol::ReadLe32(bcryptPubBlob->data() + 4), 32u);
        auto roundTripPubA = PeerProtocol::EccPublicBlobToX963(bcryptPubBlob->data(), bcryptPubBlob->size());
        EXPECT_TRUE(roundTripPubA.has_value());
        EXPECT_EQ(*roundTripPubA, *pubA);

        // 验证 ECDH 共享密钥 X 坐标（大端）
        PeerCrypto::P256KeyPair kpA{ *pubA, *privA };
        PeerCrypto::P256KeyPair kpB{ *pubB, *privB };
        auto sharedAB = PeerCrypto::ComputeEcdhSharedSecretBe32(kpA, *pubB);
        auto sharedBA = PeerCrypto::ComputeEcdhSharedSecretBe32(kpB, *pubA);
        EXPECT_TRUE(sharedAB.has_value() && sharedBA.has_value());
        std::string const expectedSharedHex =
            "0412d929f0865b14c060aed74234232cbc6fb3a7544f76d47013eeb3afd0065a";
        EXPECT_EQ(PeerProtocol::BytesToHex(*sharedAB), expectedSharedHex);
        EXPECT_EQ(*sharedAB, *sharedBA);

        // 验证 Windows BCRYPT_KDF_RAW_SECRET 小端输出翻转逻辑
        std::array<uint8_t, 32> simulatedWindowsLe{};
        for (size_t i = 0; i < 32; ++i) simulatedWindowsLe[i] = (*sharedAB)[31 - i];
        auto fixedBe = PeerProtocol::Reverse32Bytes(simulatedWindowsLe);
        EXPECT_EQ(PeerProtocol::BytesToHex(fixedBe), expectedSharedHex);

        // 验证 salt = SHA256("MiDisplay-Pair-v1:123456")
        auto salt = PeerProtocol::ComputePairSalt("123456");
        EXPECT_EQ(
            PeerProtocol::BytesToHex(salt),
            "ac83ace902ea4347c4b73a0a93732f0875df70a301e261881765f581e962fdd2");

        // 验证 96 字节 HKDF-SHA256 OKM
        auto keys = PeerProtocol::DeriveSessionKeysHkdf(
            salt,
            *sharedAB,
            PeerProtocol::SessionInfoString("control"));
        EXPECT_EQ(
            PeerProtocol::BytesToHex(keys.RawOkm96()),
            "a66b13353cac5b226a6f792e504ba986e8e112bb65031035cd76db1efaf48ad1"
            "faa27aaee7a1884cf6e23ec6200a943fb857c262b6ce5b1a6da5da36884dadba"
            "5b0d87f07a3a2c309fa12a4739427daee501ba0146c604480a26f54c6ab3a4d8");
        EXPECT_EQ(
            PeerProtocol::BytesToHex(keys.clientToServerKey),
            "a66b13353cac5b226a6f792e504ba986e8e112bb65031035cd76db1efaf48ad1");

        // 验证 AES-256-GCM 黄金密文与 16B Tag（明文 "hello", counter=1, header AAD=000000050100000000000001）
        auto nonce = PeerProtocol::BuildGcmNonce(PeerProtocol::FrameDirection::ClientToServer, 1);
        EXPECT_EQ(PeerProtocol::BytesToHex(nonce), "433253000000000000000001");

        PeerProtocol::FrameHeader hdr{};
        hdr.payloadLen = 5;
        hdr.msgType = PeerProtocol::PeerMessageType::HeartbeatPing; // 0x01
        hdr.flags = 0x00;
        hdr.streamId = 0;
        hdr.seqLow32 = 1;
        auto aad = PeerProtocol::EncodeFrameHeader(hdr);
        EXPECT_EQ(PeerProtocol::BytesToHex(aad), "000000050100000000000001");

        uint8_t const hello[] = { 'h', 'e', 'l', 'l', 'o' };
        auto sealed = PeerCrypto::Aes256GcmSeal(
            keys.clientToServerKey,
            nonce,
            aad.data(),
            aad.size(),
            hello,
            sizeof(hello));
        EXPECT_TRUE(sealed.has_value());
        EXPECT_EQ(PeerProtocol::BytesToHex(sealed->ciphertext.data(), sealed->ciphertext.size()), "f4ed6bd4cc");
        EXPECT_EQ(PeerProtocol::BytesToHex(sealed->tag), "b8e254d841ecffbcc1cb2fdace1f68d0");

        auto opened = PeerCrypto::Aes256GcmOpen(
            keys.clientToServerKey,
            nonce,
            aad.data(),
            aad.size(),
            sealed->ciphertext.data(),
            sealed->ciphertext.size(),
            sealed->tag);
        EXPECT_TRUE(opened.has_value());
        EXPECT_EQ(opened->size(), 5u);
        EXPECT_TRUE(std::memcmp(opened->data(), hello, 5) == 0);

        // 验证 ECDSA P-256 64B raw 签名与篡改拒绝
        std::string const msg = "server-id:transcript";
        auto sig = PeerCrypto::EcdsaSignRaw64(kpA, reinterpret_cast<uint8_t const*>(msg.data()), msg.size());
        EXPECT_TRUE(sig.has_value());
        EXPECT_TRUE(PeerCrypto::EcdsaVerifyRaw64(*pubA, reinterpret_cast<uint8_t const*>(msg.data()), msg.size(), *sig));
        auto badSig = *sig;
        badSig[0] ^= 0x01u;
        EXPECT_TRUE(!PeerCrypto::EcdsaVerifyRaw64(*pubA, reinterpret_cast<uint8_t const*>(msg.data()), msg.size(), badSig));
    }

    // 2. "MDH1" 握手帧编解码 + 12B 加密二进制帧 + 防重放计数器拒绝
    void TestHandshakeAndEncryptedFrameAntiReplay()
    {
        PeerProtocol::ClientHelloPacket ch{};
        ch.mode = "pair";
        ch.channel = "control";
        ch.hostId = "win-host-1";
        ch.hostName = "Moker-Win";
        ch.os = "windows";
        ch.ephPubHex = "04" + std::string(128, 'a');
        ch.idPubHex = "04" + std::string(128, 'b');
        ch.nonceHex = std::string(32, 'c');

        std::string chJson = PeerProtocol::SerializeClientHello(ch);
        auto framed = PeerProtocol::EncodeHandshakeFrame(chJson);
        EXPECT_TRUE(framed.has_value());
        EXPECT_EQ((*framed)[0], 'M');
        EXPECT_EQ((*framed)[1], 'D');
        EXPECT_EQ((*framed)[2], 'H');
        EXPECT_EQ((*framed)[3], '1');

        size_t consumed = 0;
        auto decodedJson = PeerProtocol::DecodeHandshakeFrame(framed->data(), framed->size(), &consumed);
        EXPECT_TRUE(decodedJson.has_value());
        EXPECT_EQ(consumed, framed->size());
        auto parsedCh = PeerProtocol::ParseClientHello(*decodedJson);
        EXPECT_TRUE(parsedCh.has_value());
        EXPECT_EQ(parsedCh->hostId, "win-host-1");
        EXPECT_EQ(parsedCh->mode, "pair");

        // 破坏魔数应被拒绝
        auto badFrame = *framed;
        badFrame[3] = '2';
        EXPECT_TRUE(!PeerProtocol::DecodeHandshakeFrame(badFrame.data(), badFrame.size()).has_value());

        // 双向 SessionCipher 与严格防重放检查
        auto salt = PeerProtocol::ComputePairSalt("123456");
        auto shared = PeerProtocol::HexToFixedBytes<32>(
            "0412d929f0865b14c060aed74234232cbc6fb3a7544f76d47013eeb3afd0065a");
        EXPECT_TRUE(shared.has_value());
        auto keys = PeerProtocol::DeriveSessionKeysHkdf(salt, *shared, "MiDisplay-Session-v1:control");

        PeerCrypto::SessionCipher clientCipher(keys, /*isClientRole=*/true);
        PeerCrypto::SessionCipher serverCipher(keys, /*isClientRole=*/false);

        std::string const payload1 = "hello";
        auto wire1 = clientCipher.SealFrame(
            PeerProtocol::PeerMessageType::HeartbeatPing,
            reinterpret_cast<uint8_t const*>(payload1.data()),
            payload1.size());
        EXPECT_TRUE(wire1.has_value());
        // 首帧密文和 Tag 应与黄金向量逐字节一致！
        EXPECT_EQ(wire1->size(), 12u + 5u + 16u);
        EXPECT_EQ(PeerProtocol::BytesToHex(wire1->data() + 12, 5), "f4ed6bd4cc");
        EXPECT_EQ(PeerProtocol::BytesToHex(wire1->data() + 17, 16), "b8e254d841ecffbcc1cb2fdace1f68d0");

        auto plain1 = serverCipher.OpenWireFrame(wire1->data(), wire1->size());
        EXPECT_TRUE(plain1.has_value());
        EXPECT_EQ(plain1->header.msgType, PeerProtocol::PeerMessageType::HeartbeatPing);
        EXPECT_EQ(plain1->header.seqLow32, 1u);

        // 重放同一帧必须被拒绝
        EXPECT_TRUE(!serverCipher.OpenWireFrame(wire1->data(), wire1->size()).has_value());

        // 跳过第 2 帧直接发第 3 帧（乱序）必须被拒绝
        auto wire2 = clientCipher.SealFrame(PeerProtocol::PeerMessageType::TopologyHello, nullptr, 0);
        auto wire3 = clientCipher.SealFrame(PeerProtocol::PeerMessageType::SharedLayoutSync, nullptr, 0);
        EXPECT_TRUE(wire2.has_value() && wire3.has_value());
        EXPECT_TRUE(!serverCipher.OpenWireFrame(wire3->data(), wire3->size()).has_value());

        // 篡改 Header AAD 必须被拒绝
        auto tamperedWire2 = *wire2;
        tamperedWire2[5] ^= 0x01u; // 修改 flags 字节
        EXPECT_TRUE(!serverCipher.OpenWireFrame(tamperedWire2.data(), tamperedWire2.size()).has_value());

        // 正确第 2 帧仍可解开
        auto plain2 = serverCipher.OpenWireFrame(wire2->data(), wire2->size());
        EXPECT_TRUE(plain2.has_value());
        EXPECT_EQ(plain2->header.seqLow32, 2u);

        // S2C 方向反向加密通信正常
        std::string const reply = "{\"ok\":true}";
        auto s2cWire = serverCipher.SealFrame(
            PeerProtocol::PeerMessageType::DdcRelayAck,
            reinterpret_cast<uint8_t const*>(reply.data()),
            reply.size(),
            /*streamId=*/7);
        EXPECT_TRUE(s2cWire.has_value());
        auto s2cPlain = clientCipher.OpenWireFrame(s2cWire->data(), s2cWire->size());
        EXPECT_TRUE(s2cPlain.has_value());
        EXPECT_EQ(s2cPlain->header.streamId, 7u);
        EXPECT_EQ(std::string(s2cPlain->payload.begin(), s2cPlain->payload.end()), reply);
    }

    // 3. 169.254.0.0/16 Link-Local + RFC 1918 网卡过滤 & RTT 滞回选路与瞬间故障切换
    void TestLinkLocalEligibilityAndRttHysteresis()
    {
        auto llValid = LanScanner::ParseIPv4("169.254.42.10");
        auto llLow = LanScanner::ParseIPv4("169.254.0.5");
        auto llHigh = LanScanner::ParseIPv4("169.254.255.1");
        auto pubIp = LanScanner::ParseIPv4("8.8.8.8");
        auto lanIp = LanScanner::ParseIPv4("192.168.10.22");
        EXPECT_TRUE(llValid && llLow && llHigh && pubIp && lanIp);
        EXPECT_TRUE(LanScanner::IsLinkLocalIPv4(*llValid));
        EXPECT_TRUE(LanScanner::IsPeerEligibleIPv4(*llValid));
        EXPECT_TRUE(!LanScanner::IsLinkLocalIPv4(*llLow));
        EXPECT_TRUE(!LanScanner::IsLinkLocalIPv4(*llHigh));
        EXPECT_TRUE(!LanScanner::IsPeerEligibleIPv4(*pubIp));
        EXPECT_TRUE(LanScanner::IsPeerEligibleIPv4(*lanIp));

        auto bcast = LanScanner::DirectedBroadcastIPv4("169.254.42.10", "255.255.0.0");
        EXPECT_TRUE(bcast.has_value());
        EXPECT_EQ(*bcast, "169.254.255.255");

        std::vector<LanScanner::InterfaceAddress> ifaces = {
            { "Wi-Fi", "192.168.1.50", "255.255.255.0", true, false, false },
            { "sing-box TUN", "172.19.0.1", "255.255.255.252", false, false, false },
            { "vEthernet (WSL)", "172.25.16.1", "255.255.240.0", false, true, false },
            { "Ethernet Direct", "169.254.12.34", "255.255.0.0", true, true, true },
        };
        auto filtered = LanScanner::FilterPeerInterfaces(ifaces);
        EXPECT_EQ(filtered.size(), 2u);
        EXPECT_EQ(filtered[0].ipv4, "169.254.12.34"); // 有线 Link-Local 排在最前
        EXPECT_EQ(filtered[1].ipv4, "192.168.1.50");

        // RTT 滞回选路测试
        PeerLayout::EndpointSelector sel;
        sel.UpsertBeacon("192.168.1.80", 49528, 49529, false, false, 1000);
        sel.RecordRttSample("192.168.1.80", 2000.0, 1050);
        bool switched = false;
        auto best = sel.SelectBest(1100, &switched);
        EXPECT_TRUE(best.has_value() && switched);
        EXPECT_EQ(best->ip, "192.168.1.80");

        // 同网段有线局域网出现，仅比当前快 250us（不满足 300us 滞回阈值）-> 即使连续 3 次也不抖动切换
        sel.UpsertBeacon("192.168.1.81", 49528, 49529, false, true, 1200);
        sel.RecordRttSample("192.168.1.81", 1950.0, 1250); // cost = 1750, 1750 + 300 = 2050 > 2000
        sel.RecordRttSample("192.168.1.81", 1950.0, 1300);
        sel.RecordRttSample("192.168.1.81", 1950.0, 1350);
        best = sel.SelectBest(1400, &switched);
        EXPECT_TRUE(best.has_value() && !switched);
        EXPECT_EQ(best->ip, "192.168.1.80");

        // 插入直连网线 (169.254.99.2, wired, RTT 350us -> cost = -150us):
        // 第 1 次健康探测不立即切换（需 >= 2 次），第 2 次立刻升级切换！
        sel.UpsertBeacon("169.254.99.2", 49528, 49529, true, true, 1500);
        sel.RecordRttSample("169.254.99.2", 350.0, 1550);
        best = sel.SelectBest(1600, &switched);
        EXPECT_TRUE(best.has_value() && !switched);
        EXPECT_EQ(best->ip, "192.168.1.80");

        sel.RecordRttSample("169.254.99.2", 350.0, 1700);
        best = sel.SelectBest(1750, &switched);
        EXPECT_TRUE(best.has_value() && switched);
        EXPECT_EQ(best->ip, "169.254.99.2");

        // 拔掉网线（标记失败）-> 瞬间切到次优存活有线 LAN 端点 192.168.1.81
        sel.RecordRttSample("192.168.1.80", 2100.0, 1800);
        sel.MarkEndpointFailed("169.254.99.2");
        best = sel.SelectBest(1850, &switched);
        EXPECT_TRUE(best.has_value() && switched);
        EXPECT_EQ(best->ip, "192.168.1.81");

        // 有线 LAN 超时（> 2500ms 无响应），仅 Wi-Fi 保持活跃 -> 自动超时故障切换至 Wi-Fi 192.168.1.80
        sel.RecordRttSample("192.168.1.80", 2100.0, 4400);
        best = sel.SelectBest(4500, &switched);
        EXPECT_TRUE(best.has_value() && switched);
        EXPECT_EQ(best->ip, "192.168.1.80");
    }

    // 4. EDID 物理毫米 & 序列号解析、物理毫米跨屏坐标对称往返、公共边缝与布局冲突仲裁
    void TestPhysicalMmMappingAndEdidParsing()
    {
        // 构造标准 128B EDID：27" 597mm x 336mm (0x255 x 0x150)，序列号 0x12345678
        std::array<uint8_t, 128> edid{};
        uint8_t const magic[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
        std::memcpy(edid.data(), magic, 8);
        edid[12] = 0x78; edid[13] = 0x56; edid[14] = 0x34; edid[15] = 0x12; // LE serial
        edid[21] = 60; edid[22] = 34; // fallback cm
        edid[54] = 0x02; edid[55] = 0x3A; // non-zero pixel clock -> DTD1 valid
        edid[66] = 0x55; // hMm low 8 = 0x55
        edid[67] = 0x50; // vMm low 8 = 0x50
        edid[68] = 0x21; // hMm high 4 = 2 (0x255 = 597), vMm high 4 = 1 (0x150 = 336)

        auto parsedEdid = SystemDisplay::ParseEdidPhysicalInfo(edid.data(), edid.size());
        EXPECT_EQ(parsedEdid.serialNumber, 0x12345678u);
        EXPECT_NEAR(parsedEdid.widthMm, 597.0, 0.01);
        EXPECT_NEAR(parsedEdid.heightMm, 336.0, 0.01);

        // 竖屏 Windows (2160 x 3840) 必须满足 orientedWidthMm <= orientedHeightMm (336 x 597)
        auto [ow, oh] = SystemDisplay::NormalizeOrientedSizeMm(597.0, 336.0, 2160, 3840, 90);
        EXPECT_NEAR(ow, 336.0, 0.01);
        EXPECT_NEAR(oh, 597.0, 0.01);

        // 构造横屏 Mac (597 x 336 mm, 2560 x 1440) + 右侧竖屏 Windows (336 x 597 mm, 1440 x 2560)
        PeerProtocol::PeerDisplayDescriptor mac{};
        mac.displayKey = "mac-1";
        mac.boundsX = 0; mac.boundsY = 0; mac.boundsW = 2560; mac.boundsH = 1440;
        mac.orientedWidthMm = 597.0; mac.orientedHeightMm = 336.0;

        PeerProtocol::PeerDisplayDescriptor win{};
        win.displayKey = "win-1";
        win.boundsX = 0; win.boundsY = 0; win.boundsW = 1440; win.boundsH = 2560;
        win.orientedWidthMm = 336.0; win.orientedHeightMm = 597.0;

        auto defLayout = PeerLayout::MakeDefaultLayout("mac-host", mac, "win-host", win, 1765756900000);
        EXPECT_EQ(defLayout.revision, 0);
        EXPECT_EQ(defLayout.adjacency.edgeOnAnchor, "right");
        EXPECT_NEAR(defLayout.adjacency.offsetMm, -130.5, 0.001);

        // 中点跨屏：Mac y=720 (168mm) -> Win q_mm = 168 - (-130.5) = 298.5mm (50% of 597mm) -> Win y=1280!
        auto toWin = PeerLayout::MapAnchorToPeer(
            mac, win, PeerLayout::AdjacencyEdge::Right, defLayout.adjacency.offsetMm, 2559.0, 720.0);
        EXPECT_TRUE(toWin.insideOverlapSeam);
        EXPECT_NEAR(toWin.x, 1.0, 0.001);
        EXPECT_NEAR(toWin.y, 1280.0, 0.01);

        // 逆向对称往返：Win y=1280 -> Mac y=720!
        auto backMac = PeerLayout::MapPeerToAnchor(
            mac, win, PeerLayout::AdjacencyEdge::Right, defLayout.adjacency.offsetMm, 0.0, toWin.y);
        EXPECT_TRUE(backMac.insideOverlapSeam);
        EXPECT_NEAR(backMac.x, 2559.0, 0.001);
        EXPECT_NEAR(backMac.y, 720.0, 0.01);

        // 非中点任意重叠位置对称往返（Mac y=360 -> 84mm -> Win 214.5mm -> back to 360）
        auto toWinQuarter = PeerLayout::MapAnchorToPeer(
            mac, win, PeerLayout::AdjacencyEdge::Right, -130.5, 2559.0, 360.0);
        auto backMacQuarter = PeerLayout::MapPeerToAnchor(
            mac, win, PeerLayout::AdjacencyEdge::Right, -130.5, 0.0, toWinQuarter.y);
        EXPECT_NEAR(backMacQuarter.y, 360.0, 0.01);

        // 上下边缝对称往返测试（top / bottom）
        auto toWinBottom = PeerLayout::MapAnchorToPeer(
            mac, win, PeerLayout::AdjacencyEdge::Bottom, 130.5, 1280.0, 1439.0);
        EXPECT_TRUE(toWinBottom.insideOverlapSeam);
        EXPECT_NEAR(toWinBottom.y, 1.0, 0.001);
        auto backMacTop = PeerLayout::MapPeerToAnchor(
            mac, win, PeerLayout::AdjacencyEdge::Bottom, 130.5, toWinBottom.x, 0.0);
        EXPECT_NEAR(backMacTop.x, 1280.0, 0.01);

        // 有效公共边缝计算（Mac 全高 336mm 均落在 Win 597mm 中间 [130.5, 466.5] mm）
        auto seam = PeerLayout::ComputeOverlapSeam(mac, win, PeerLayout::AdjacencyEdge::Right, -130.5);
        EXPECT_TRUE(seam.hasOverlap);
        EXPECT_NEAR(seam.overlapMm, 336.0, 0.01);
        EXPECT_NEAR(seam.anchorStartLogical, 0.0, 0.01);
        EXPECT_NEAR(seam.anchorEndLogical, 1440.0, 0.01);
        EXPECT_NEAR(seam.peerStartMm, 130.5, 0.01);
        EXPECT_NEAR(seam.peerEndMm, 466.5, 0.01);

        // SharedPeerLayout 冲突仲裁（revision > updatedAtMs > updatedByHostId）
        auto localL = defLayout; localL.revision = 2; localL.updatedAtMs = 1000; localL.updatedByHostId = "a";
        auto remoteL = defLayout; remoteL.revision = 3; remoteL.updatedAtMs = 900; remoteL.updatedByHostId = "b";
        EXPECT_EQ(PeerLayout::ResolveLayoutConflict(localL, remoteL).revision, 3);

        remoteL.revision = 2; remoteL.updatedAtMs = 2000;
        EXPECT_EQ(PeerLayout::ResolveLayoutConflict(localL, remoteL).updatedAtMs, 2000);

        remoteL.updatedAtMs = 1000; remoteL.updatedByHostId = "z";
        EXPECT_EQ(PeerLayout::ResolveLayoutConflict(localL, remoteL).updatedByHostId, "z");
    }

    // 5. 跨主机 DDC 物理屏匹配 + JSON 协议与 PeerLinkConfig 持久化往返
    void TestCrossHostDdcMatchingAndConfigRoundTrip()
    {
        PeerProtocol::PeerDisplayDescriptor localA{};
        localA.displayKey = "win-dell-1";
        localA.pnpId = "DELA1B2";
        localA.serialNumber = 111111;
        localA.anchoredVcp60 = 17; // HDMI1

        PeerProtocol::PeerDisplayDescriptor localB{};
        localB.displayKey = "win-dell-2";
        localB.pnpId = "DELA1B2";
        localB.serialNumber = 222222;
        localB.anchoredVcp60 = 18; // HDMI2

        PeerProtocol::PeerDisplayDescriptor localC{};
        localC.displayKey = "win-lg-1";
        localC.pnpId = "GSM5B99";
        localC.serialNumber = 0; // 无序列号，走唯一 PnP ID 回退

        PeerProtocol::PeerDisplayDescriptor peerB{};
        peerB.displayKey = "mac-dell-2";
        peerB.pnpId = "dela1b2";
        peerB.serialNumber = 222222;
        peerB.anchoredVcp60 = 15; // DP1

        PeerProtocol::PeerDisplayDescriptor peerC{};
        peerC.displayKey = "mac-lg-1";
        peerC.pnpId = "GSM5B99";
        peerC.serialNumber = 999999;
        peerC.anchoredVcp60 = 16; // DP2

        auto matches = PeerLayout::MatchCrossHostMonitors({ localA, localB, localC }, { peerB, peerC });
        EXPECT_EQ(matches.size(), 2u);
        EXPECT_EQ(matches[0].localIndex, 1u);
        EXPECT_EQ(matches[0].peerIndex, 0u);
        EXPECT_TRUE(matches[0].exactSerialMatch);
        EXPECT_EQ(matches[1].localIndex, 2u);
        EXPECT_EQ(matches[1].peerIndex, 1u);
        EXPECT_TRUE(!matches[1].exactSerialMatch);

        // 远端 DDC 中继定位
        PeerProtocol::DdcRelayRequest req{};
        req.requestId = "req-001";
        req.pnpId = "DELA1B2";
        req.serialNumber = 222222;
        req.vcpCode = 0x60;
        req.targetInputCode = 15;
        auto targetIdx = PeerLayout::FindMatchingDisplayForDdcRelay({ localA, localB, localC }, req);
        EXPECT_TRUE(targetIdx.has_value());
        EXPECT_EQ(*targetIdx, 1u);

        // DdcRelayRequest / DdcRelayAck JSON 往返
        auto reqParsed = PeerProtocol::ParseDdcRelayRequest(PeerProtocol::SerializeDdcRelayRequest(req));
        EXPECT_TRUE(reqParsed.has_value());
        EXPECT_EQ(*reqParsed, req);

        PeerProtocol::DdcRelayAck ack{ "req-001", true, "", "win-dell-2" };
        auto ackParsed = PeerProtocol::ParseDdcRelayAck(PeerProtocol::SerializeDdcRelayAck(ack));
        EXPECT_TRUE(ackParsed.has_value());
        EXPECT_EQ(*ackParsed, ack);

        // PeerLinkConfig JSON 往返
        PeerProtocol::PeerLinkConfig cfg{};
        cfg.localHostId = "550e8400-e29b-41d4-a716-446655440000";
        cfg.localIdPubHex = "04" + std::string(128, '1');
        cfg.localIdPrivHex = std::string(64, '2');
        cfg.trustedPeer = PeerProtocol::TrustedPeerRecord{
            "660e8400-e29b-41d4-a716-446655440001",
            "Moker-Mac",
            "macos",
            "04" + std::string(128, '3')
        };
        cfg.sharedLayout.revision = 5;
        cfg.sharedLayout.updatedByHostId = cfg.localHostId;
        cfg.sharedLayout.updatedAtMs = 1765756900000;
        cfg.sharedLayout.adjacency = {
            cfg.localHostId, "win-dell-2", "660e8400-e29b-41d4-a716-446655440001", "mac-dell-2", "left", -42.5
        };

        std::string cfgJson = PeerProtocol::SerializePeerLinkConfig(cfg);
        auto cfgParsed = PeerProtocol::ParsePeerLinkConfig(cfgJson);
        EXPECT_TRUE(cfgParsed.has_value());
        EXPECT_EQ(*cfgParsed, cfg);
    }
} // namespace

int main()
{
    std::cout << "PeerLink Wire Contract v1 (Windows Portable Suite):\n";
    RunTest("Ground-Truth NIST P-256 + HKDF-96 + AES-256-GCM + BCrypt LE Reversal + ECDSA", TestGroundTruthCryptoVector);
    RunTest("MDH1 Handshake Framing + 12B Encrypted Binary Frame + Anti-Replay Rejection", TestHandshakeAndEncryptedFrameAntiReplay);
    RunTest("169.254.0.0/16 Link-Local + RFC 1918 Filter & RTT Hysteresis Failover", TestLinkLocalEligibilityAndRttHysteresis);
    RunTest("EDID Physical mm/Serial + Portrait Normalization + mm Mapping Symmetry & Seam", TestPhysicalMmMappingAndEdidParsing);
    RunTest("Cross-Host DDC Matching + DdcRelay JSON + PeerLinkConfig Round-Trip", TestCrossHostDdcMatchingAndConfigRoundTrip);

    std::cout << "\n结果: " << g_passed << "/" << (g_passed + g_failed) << " 通过\n";
    return g_failed == 0 ? 0 : 1;
}
