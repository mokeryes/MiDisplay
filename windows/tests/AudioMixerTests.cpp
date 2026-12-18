#include "AudioDspPipeline.h"
#include "AudioMixerProtocol.h"
#include "PeerProtocol.h"
#include "TrayProtocol.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <type_traits>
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
#define EXPECT_NEAR(a, b, eps) do { if (std::fabs(static_cast<double>(a) - static_cast<double>(b)) > (eps)) { Fail(#a " ~= " #b, __LINE__); return; } } while (0)

    void RunTest(char const* name, void (*fn)())
    {
        int const beforeFail = g_failed;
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

    // 1. 双端共享 Golden Hex Vector 1 (48B 数据帧) & Vector 2 (32B DTX 心跳帧) + MTU 边界
    void TestGoldenHexVectorsAndMtu()
    {
        auto keyOpt = PeerProtocol::HexToFixedBytes<AudioMixer::kSessionKeyBytes>("00112233445566778899aabbccddeeff");
        EXPECT_TRUE(keyOpt.has_value());
        auto const& key = *keyOpt;

        // Vector 1: 48B 数据帧
        AudioMixer::AudioUdpFrameHeader h1{};
        h1.version = 1;
        h1.isDtxHeartbeat = false;
        h1.isEncrypted = false;
        h1.channels = 2;
        h1.codec = AudioMixer::AudioCodecKind::Pcm16Le48k;
        h1.streamKind = AudioMixer::AudioStreamKind::HostSystemAudio;
        h1.frameSamples = 4;
        h1.sourceHostShortId = 0x12345678u;
        h1.seq = 42u;
        h1.captureMonotonicUs = 0x0000018E1A2B3C4Dull;

        EXPECT_EQ(AudioMixer::PackVersionFlags(h1), 0x48u);

        int16_t const pcm1[8] = { 0, 32767, -32768, 12345, -12345, 1000, -1000, 42 };
        auto payload1 = AudioMixer::Int16ToPcm16Le(pcm1, 8);
        auto wire1 = AudioMixer::EncodeUdpFrame(h1, payload1.data(), payload1.size(), key);
        EXPECT_EQ(wire1.size(), 48u);

        std::string const expectedHex1 =
            "4d44413148010004123456780000002a0000018e1a2b3c4dfd074225df6fd9da"
            "0000ff7f00803930c7cfe80318fc2a00";
        EXPECT_EQ(PeerProtocol::BytesToHex(wire1.data(), wire1.size()), expectedHex1);

        AudioMixer::AudioUdpFrameHeader decH1{};
        std::vector<uint8_t> decP1;
        EXPECT_TRUE(AudioMixer::DecodeUdpFrame(wire1.data(), wire1.size(), key, decH1, decP1));
        EXPECT_EQ(decH1.version, 1u);
        EXPECT_EQ(decH1.isDtxHeartbeat, false);
        EXPECT_EQ(decH1.isEncrypted, false);
        EXPECT_EQ(decH1.channels, 2u);
        EXPECT_EQ(decH1.codec, AudioMixer::AudioCodecKind::Pcm16Le48k);
        EXPECT_EQ(decH1.streamKind, AudioMixer::AudioStreamKind::HostSystemAudio);
        EXPECT_EQ(decH1.frameSamples, 4u);
        EXPECT_EQ(decH1.sourceHostShortId, 0x12345678u);
        EXPECT_EQ(decH1.seq, 42u);
        EXPECT_EQ(decH1.captureMonotonicUs, 0x0000018E1A2B3C4Dull);
        EXPECT_EQ(decH1.authTag64, 0xfd074225df6fd9daull);
        EXPECT_EQ(decP1, payload1);

        // 篡改载荷任一字节必须拒绝
        auto tampered = wire1;
        tampered.back() ^= 0x01u;
        EXPECT_TRUE(!AudioMixer::DecodeUdpFrame(tampered.data(), tampered.size(), key, decH1, decP1));

        // Vector 2: 32B DTX 心跳帧
        AudioMixer::AudioUdpFrameHeader h2{};
        h2.version = 1;
        h2.isDtxHeartbeat = true;
        h2.isEncrypted = false;
        h2.channels = 1;
        h2.codec = AudioMixer::AudioCodecKind::Pcm16Le48k;
        h2.streamKind = AudioMixer::AudioStreamKind::GlobalActiveMic;
        h2.frameSamples = 480;
        h2.sourceHostShortId = 0x89ABCDEFu;
        h2.seq = 1001u;
        h2.captureMonotonicUs = 0x0000000005F5E100ull;

        EXPECT_EQ(AudioMixer::PackVersionFlags(h2), 0x64u);

        auto wire2 = AudioMixer::EncodeUdpFrame(h2, nullptr, 0, key);
        EXPECT_EQ(wire2.size(), 32u);

        std::string const expectedHex2 =
            "4d444131640201e089abcdef000003e90000000005f5e1008cd3a202b275d38e";
        EXPECT_EQ(PeerProtocol::BytesToHex(wire2.data(), wire2.size()), expectedHex2);

        AudioMixer::AudioUdpFrameHeader decH2{};
        std::vector<uint8_t> decP2;
        EXPECT_TRUE(AudioMixer::DecodeUdpFrame(wire2.data(), wire2.size(), key, decH2, decP2));
        EXPECT_EQ(decH2.isDtxHeartbeat, true);
        EXPECT_EQ(decH2.channels, 1u);
        EXPECT_EQ(decH2.streamKind, AudioMixer::AudioStreamKind::GlobalActiveMic);
        EXPECT_EQ(decH2.frameSamples, 480u);
        EXPECT_EQ(decH2.sourceHostShortId, 0x89ABCDEFu);
        EXPECT_EQ(decH2.seq, 1001u);
        EXPECT_EQ(decH2.captureMonotonicUs, 0x0000000005F5E100ull);
        EXPECT_EQ(decH2.authTag64, 0x8cd3a202b275d38eull);
        EXPECT_TRUE(decP2.empty());

        // 5ms 立体声包总长 = 32 + 240*2*2 = 992B < 1280B（免 IP 分片）
        std::vector<float> stereo5ms(240 * 2, 0.25f);
        auto stereoPayload = AudioMixer::FloatToPcm16Le(stereo5ms.data(), stereo5ms.size());
        AudioMixer::AudioUdpFrameHeader h5ms{};
        h5ms.channels = 2;
        h5ms.frameSamples = 240;
        auto wire5ms = AudioMixer::EncodeUdpFrame(h5ms, stereoPayload.data(), stereoPayload.size(), key);
        EXPECT_EQ(wire5ms.size(), 992u);
        EXPECT_TRUE(wire5ms.size() < AudioMixer::kMaxUnfragmentedUdpBytes);
    }

    // 2. 0x40..0x46 枚举值与全量 JSON 往返
    void TestControlPlaneJsonRoundTrip()
    {
        EXPECT_EQ(PeerProtocol::kUdpAudioMediaPort, 49530u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::AudioSessionHello), 0x40u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::AudioCatalogSync), 0x41u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::AudioMixerStateSync), 0x42u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::AudioTileMutation), 0x43u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::AudioGlobalVolumeStep), 0x44u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::AudioStreamSubscription), 0x45u);
        EXPECT_EQ(static_cast<uint8_t>(PeerProtocol::PeerMessageType::AudioDiagnosticStats), 0x46u);

        // 0x40 AudioSessionHello
        AudioMixer::AudioSessionHelloPacket hello{};
        hello.v = 1;
        hello.hostId = "550e8400-e29b-41d4-a716-446655440000";
        hello.hostShortId = AudioMixer::DeriveHostShortId(hello.hostId);
        EXPECT_TRUE(hello.hostShortId != 0u);
        hello.udpMediaPort = 49530;
        hello.sessionKeyHex = "00112233445566778899aabbccddeeff";
        hello.capabilities = { "pcm16_5ms", "dtx", "aec3" };
        hello.osVersion = "Windows 11 24H2";
        auto helloParsed = AudioMixer::ParseAudioSessionHello(AudioMixer::SerializeAudioSessionHello(hello));
        EXPECT_TRUE(helloParsed.has_value());
        EXPECT_EQ(*helloParsed, hello);

        // 0x41 AudioCatalogSync
        AudioMixer::AudioCatalogSyncPacket cat{};
        cat.hostId = hello.hostId;
        cat.catalogRev = 7;
        cat.hasVirtualMicSink = true;
        cat.virtualMicName = "CABLE Input (VB-Audio Virtual Cable)";
        AudioMixer::AudioEndpointDescriptor mic{};
        mic.globalId = AudioMixer::MakeDeviceGlobalId(cat.hostId, "mic-usb-01");
        mic.hostId = cat.hostId;
        mic.hostShortName = "Windows";
        mic.platformUid = "mic-usb-01";
        mic.displayName = "USB Condenser Mic";
        mic.isInput = true;
        mic.kind = AudioMixer::AudioEndpointKind::ExternalMic;
        mic.gainMode = AudioMixer::OutputGainControlMode::OsEndpointHardware;
        cat.mics.push_back(mic);

        AudioMixer::AudioEndpointDescriptor spk{};
        spk.globalId = AudioMixer::MakeDeviceGlobalId(cat.hostId, "disp-27u");
        spk.hostId = cat.hostId;
        spk.hostShortName = "Windows";
        spk.platformUid = "disp-27u";
        spk.displayName = "Redmi 27U";
        spk.isInput = false;
        spk.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
        spk.gainMode = AudioMixer::OutputGainControlMode::SmartMonitorBleAdb;
        spk.linkedDisplayKey = "XMI27B3-1234";
        cat.outputs.push_back(spk);

        auto catParsed = AudioMixer::ParseAudioCatalogSync(AudioMixer::SerializeAudioCatalogSync(cat));
        EXPECT_TRUE(catParsed.has_value());
        EXPECT_EQ(*catParsed, cat);

        // 0x42 AudioMixerStateSync
        AudioMixer::AudioMixerStateSyncPacket sync{};
        sync.stateEpoch = 19;
        sync.writerHostId = hello.hostId;
        sync.activeMicId = mic.globalId;
        sync.activeMicSelectionStamp = { 5, hello.hostId };
        sync.micMuted = false;
        sync.micVolume = 78;
        sync.micStates[mic.globalId] = { 78, 78, false, { 5, hello.hostId } };
        sync.micReceiverHostIds = { hello.hostId, "mac-host-01" };
        sync.micReceivers[hello.hostId] = true;
        sync.micReceivers["mac-host-01"] = true;
        sync.micReceiverStamps[hello.hostId] = { 6, hello.hostId };
        sync.micReceiverStamps["mac-host-01"] = { 6, hello.hostId };
        sync.hostStates[hello.hostId] = { 80, 80, false, { 7, hello.hostId } };
        sync.outputStates[spk.globalId] = { 35, 35, false, { 8, hello.hostId } };
        auto syncParsed = AudioMixer::ParseAudioMixerStateSync(AudioMixer::SerializeAudioMixerStateSync(sync));
        EXPECT_TRUE(syncParsed.has_value());
        EXPECT_EQ(*syncParsed, sync);

        // 0x43 AudioTileMutation
        AudioMixer::AudioTileMutationPacket mut{};
        mut.entityKind = "output";
        mut.entityId = spk.globalId;
        mut.volume = 42;
        mut.preMuteVolume = 42;
        mut.muted = false;
        mut.enabled = true;
        mut.lamportSeq = 9;
        mut.writerHostId = hello.hostId;
        auto mutParsed = AudioMixer::ParseAudioTileMutation(AudioMixer::SerializeAudioTileMutation(mut));
        EXPECT_TRUE(mutParsed.has_value());
        EXPECT_EQ(*mutParsed, mut);

        // 0x44 AudioGlobalVolumeStep
        AudioMixer::AudioGlobalVolumeStepPacket step{};
        step.senderHostId = hello.hostId;
        step.action = "up";
        step.deltaPct = 4;
        step.eventId = 1001;
        auto stepParsed = AudioMixer::ParseAudioGlobalVolumeStep(AudioMixer::SerializeAudioGlobalVolumeStep(step));
        EXPECT_TRUE(stepParsed.has_value());
        EXPECT_EQ(*stepParsed, step);

        // 0x45 AudioStreamSubscription
        AudioMixer::AudioStreamSubscriptionPacket sub{};
        sub.subscriberHostId = "mac-host-01";
        sub.wantSystemAudio = true;
        sub.wantActiveMic = false;
        sub.targetUdpPort = 49530;
        auto subParsed = AudioMixer::ParseAudioStreamSubscription(AudioMixer::SerializeAudioStreamSubscription(sub));
        EXPECT_TRUE(subParsed.has_value());
        EXPECT_EQ(*subParsed, sub);

        // 0x46 AudioDiagnosticStats
        AudioMixer::AudioDiagnosticStatsPacket diag{};
        diag.hostId = hello.hostId;
        diag.jitterMs = 1.25;
        diag.packetLossPermille = 3;
        diag.asrcRatioPpm = -48.5;
        diag.ringLevelMs = 10.2;
        diag.aecDelayMs = 64;
        diag.aecErleDb = 28.5;
        auto diagParsed = AudioMixer::ParseAudioDiagnosticStats(AudioMixer::SerializeAudioDiagnosticStats(diag));
        EXPECT_TRUE(diagParsed.has_value());
        EXPECT_EQ(diagParsed->hostId, diag.hostId);
        EXPECT_NEAR(diagParsed->jitterMs, diag.jitterMs, 1e-3);
        EXPECT_EQ(diagParsed->packetLossPermille, diag.packetLossPermille);
        EXPECT_NEAR(diagParsed->asrcRatioPpm, diag.asrcRatioPpm, 1e-3);
        EXPECT_NEAR(diagParsed->ringLevelMs, diag.ringLevelMs, 1e-3);
        EXPECT_EQ(diagParsed->aecDelayMs, diag.aecDelayMs);
        EXPECT_NEAR(diagParsed->aecErleDb, diag.aecErleDb, 1e-3);
    }

    // 3. TrayProtocol POD 静态断言与 Command::Exit 边界校验
    void TestTrayProtocolPodAndCommandBounds()
    {
        static_assert(std::is_trivially_copyable_v<TrayProtocol::Snapshot>);
        static_assert(std::is_trivially_copyable_v<TrayProtocol::AudioMixerCommandPayload>);
        static_assert(std::is_trivially_copyable_v<TrayProtocol::AudioMicSlot>);
        static_assert(std::is_trivially_copyable_v<TrayProtocol::AudioHostSlot>);
        static_assert(std::is_trivially_copyable_v<TrayProtocol::AudioOutputSlot>);

        EXPECT_EQ(TrayProtocol::AudioMixerCommandId, static_cast<ULONG_PTR>(4));
        EXPECT_EQ(TrayProtocol::MaxAudioMics, 12);
        EXPECT_EQ(TrayProtocol::MaxAudioHosts, 6);
        EXPECT_EQ(TrayProtocol::MaxAudioOutputs, 16);

        // 所有新增命令严格位于 Refresh..Exit 区间且 < Exit
        auto const checkInRange = [](TrayProtocol::Command cmd) {
            return static_cast<UINT>(cmd) >= static_cast<UINT>(TrayProtocol::Command::Refresh)
                && static_cast<UINT>(cmd) < static_cast<UINT>(TrayProtocol::Command::Exit);
        };
        EXPECT_TRUE(checkInRange(TrayProtocol::Command::SetShowAudioMixer));
        EXPECT_TRUE(checkInRange(TrayProtocol::Command::SetAutoSpeakerAec));
        EXPECT_TRUE(checkInRange(TrayProtocol::Command::ToggleAllAudioHosts));
        EXPECT_TRUE(checkInRange(TrayProtocol::Command::SetAudioExpandedColumn));

        TrayProtocol::Snapshot snap{};
        EXPECT_TRUE(snap.showAudioMixerInPanel);
        EXPECT_TRUE(snap.autoSpeakerAecEnabled);
        EXPECT_TRUE(!snap.aecCurrentlyActive);
        EXPECT_EQ(snap.audioExpandedColumn, 0);
        EXPECT_EQ(snap.audioMicCount, 0);
        EXPECT_EQ(snap.audioHostCount, 0);
        EXPECT_EQ(snap.audioOutputCount, 0);
    }

    // 4. 乘法级联与防双重衰减拆分算子
    void TestCascadeGainAntiDoubleAttenuation()
    {
        // OS 硬件端点：Vol(Win)=80%, Vol(AirPods)=20% -> 声学 16%，数字乘子 0.80f，硬件目标 20%
        auto hw = AudioMixer::ComputeCascadeGainSplit(
            80, false, 20, false, AudioMixer::OutputGainControlMode::OsEndpointHardware);
        EXPECT_NEAR(hw.effectiveAcousticPercent, 16.0f, 1e-4);
        EXPECT_EQ(hw.hardwareTargetPercent, 20);
        EXPECT_NEAR(hw.digitalStreamMultiplier, 0.80f, 1e-5);
        EXPECT_TRUE(!hw.hardwareMuted);

        // BLE/ADB 与 DDC 0x62 同理防双重衰减
        auto ble = AudioMixer::ComputeCascadeGainSplit(
            60, false, 20, false, AudioMixer::OutputGainControlMode::SmartMonitorBleAdb);
        EXPECT_NEAR(ble.effectiveAcousticPercent, 12.0f, 1e-4);
        EXPECT_EQ(ble.hardwareTargetPercent, 20);
        EXPECT_NEAR(ble.digitalStreamMultiplier, 0.60f, 1e-5);

        auto ddc = AudioMixer::ComputeCascadeGainSplit(
            50, false, 40, false, AudioMixer::OutputGainControlMode::DdcHardwareVcp62);
        EXPECT_NEAR(ddc.effectiveAcousticPercent, 20.0f, 1e-4);
        EXPECT_EQ(ddc.hardwareTargetPercent, 40);
        EXPECT_NEAR(ddc.digitalStreamMultiplier, 0.50f, 1e-5);

        // 纯软件数字输出：乘积全部落在软件侧
        auto sw = AudioMixer::ComputeCascadeGainSplit(
            80, false, 20, false, AudioMixer::OutputGainControlMode::PureSoftwareDigital);
        EXPECT_NEAR(sw.effectiveAcousticPercent, 16.0f, 1e-4);
        EXPECT_EQ(sw.hardwareTargetPercent, 100);
        EXPECT_NEAR(sw.digitalStreamMultiplier, 0.16f, 1e-5);

        // 静音态输出数字乘子归零
        auto mutedOut = AudioMixer::ComputeCascadeGainSplit(
            80, false, 20, true, AudioMixer::OutputGainControlMode::OsEndpointHardware);
        EXPECT_NEAR(mutedOut.effectiveAcousticPercent, 0.0f, 1e-5);
        EXPECT_NEAR(mutedOut.digitalStreamMultiplier, 0.0f, 1e-5);
        EXPECT_TRUE(mutedOut.hardwareMuted);
    }

    // 5. 零滑轨手势、单选互斥换麦、Per-Entity LWW 合并与统一音量键
    void TestScrubGestureLwwAndStateReducer()
    {
        // |dx| = 4.2 < 5 -> 单击而非拖动
        auto tapSample = AudioMixer::LiquidScrubMath::ComputeMove(4.2, 180.0, 50, false);
        EXPECT_TRUE(!tapSample.isDragging);
        EXPECT_TRUE(AudioMixer::LiquidScrubMath::IsTapOnPointerUp(tapSample.isDragging));
        EXPECT_EQ(tapSample.nextVolume, 50);

        // |dx| = 42 >= 5 -> 拖动，S = max(100, 0.85*180) = 153 -> round(50 + 42/153*100) = 77
        auto dragSample = AudioMixer::LiquidScrubMath::ComputeMove(42.0, 180.0, 50, false);
        EXPECT_TRUE(dragSample.isDragging);
        EXPECT_EQ(dragSample.nextVolume, 77);
        EXPECT_TRUE(!dragSample.muted);

        // 单选互斥换麦：0% 自动恢复 70%
        AudioMixer::DistributedAudioMixerState st{};
        st.micStates["mac::mic1"] = { 0, 0, true, { 1, "mac" } };
        bool const revealed = AudioMixer::StateReducer::SelectActiveMic(st, "mac::mic1", { 2, "mac" });
        EXPECT_TRUE(revealed);
        EXPECT_EQ(*st.activeMicGlobalId, "mac::mic1");
        EXPECT_EQ(st.micStates["mac::mic1"].volume, 70);
        EXPECT_TRUE(!st.micStates["mac::mic1"].muted);

        // Per-Entity LWW 合并（并发互不覆盖 + 字典序破平局）
        AudioMixer::DistributedAudioMixerState macSt{};
        macSt.hostSources["mac"] = { 65, 65, false, { 10, "mac" } };
        macSt.outputDevices["mac::airpods"] = { 30, 30, false, { 10, "mac" } };

        AudioMixer::DistributedAudioMixerState winSt{};
        winSt.hostSources["win"] = { 85, 85, false, { 10, "win" } };
        winSt.outputDevices["mac::airpods"] = { 45, 45, false, { 10, "win" } }; // 同 seq=10，"win" > "mac" 胜出

        auto mergedA = macSt;
        AudioMixer::StateReducer::MergeRemoteState(mergedA, winSt);
        auto mergedB = winSt;
        AudioMixer::StateReducer::MergeRemoteState(mergedB, macSt);
        EXPECT_EQ(mergedA, mergedB);
        EXPECT_EQ(mergedA.hostSources["mac"].volume, 65);
        EXPECT_EQ(mergedA.hostSources["win"].volume, 85);
        EXPECT_EQ(mergedA.outputDevices["mac::airpods"].volume, 45);
        EXPECT_EQ(mergedA.outputDevices["mac::airpods"].stamp.writerHostId, "win");

        // 幂等性
        auto mergedAgain = mergedA;
        AudioMixer::StateReducer::MergeRemoteState(mergedAgain, winSt);
        EXPECT_EQ(mergedAgain, mergedA);

        // DirectHardwareBypass 判定
        EXPECT_TRUE(AudioMixer::StateReducer::ShouldUseDirectHardwareBypass(
            false, false, { "win::def" }, "win::def", 100, false));
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldUseDirectHardwareBypass(
            true, false, { "win::def" }, "win::def", 100, false));
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldUseDirectHardwareBypass(
            false, false, { "win::def", "win::spk2" }, "win::def", 100, false));
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldUseDirectHardwareBypass(
            false, false, { "win::def" }, "win::def", 80, false));
    }

    // 6. 防社死耳机断连硬保护状态机
    void TestHeadphoneDisconnectAntiEmbarrassment()
    {
        std::vector<AudioMixer::AudioEndpointDescriptor> catalog;
        AudioMixer::AudioEndpointDescriptor airpods{};
        airpods.globalId = "mac::airpods";
        airpods.hostId = "mac";
        airpods.kind = AudioMixer::AudioEndpointKind::Headphones;
        airpods.isOnline = true;
        catalog.push_back(airpods);

        AudioMixer::AudioEndpointDescriptor builtIn{};
        builtIn.globalId = "mac::builtin";
        builtIn.hostId = "mac";
        builtIn.kind = AudioMixer::AudioEndpointKind::BuiltInSpeaker;
        builtIn.isOnline = true;
        catalog.push_back(builtIn);

        AudioMixer::DistributedAudioMixerState st{};
        st.outputDevices["mac::airpods"] = { 40, 40, false, { 1, "mac" } };
        st.outputDevices["mac::builtin"] = { 50, 50, true, { 1, "mac" } };

        auto guard = AudioMixer::StateReducer::HandleOutputDisconnected(st, catalog, "mac::airpods", { 2, "mac" });
        EXPECT_TRUE(guard.wasPersonalHeadphone);
        EXPECT_TRUE(guard.shouldEngageLocalMuteGuard);
        EXPECT_EQ(guard.remainingActiveOutputsOnHost, 0);
        EXPECT_TRUE(!catalog[0].isOnline);
        EXPECT_TRUE(catalog[0].isSuspendedByDisconnect);
        EXPECT_TRUE(st.outputDevices["mac::airpods"].muted);
        // 严禁点亮内置扬声器
        EXPECT_TRUE(st.outputDevices["mac::builtin"].muted);
    }

    // 7. AEC3 24 组合真值表（{无麦, 闭麦, 开麦} × {无输出, 仅AirPods, AirPods+27U, 仅扬声器} × {开, 关}）
    void TestAec3TruthTable24Combinations()
    {
        AudioMixer::AudioEndpointDescriptor hp{};
        hp.globalId = "mac::airpods";
        hp.hostId = "mac";
        hp.kind = AudioMixer::AudioEndpointKind::Headphones;
        hp.isOnline = true;

        AudioMixer::AudioEndpointDescriptor disp{};
        disp.globalId = "win::27u";
        disp.hostId = "win";
        disp.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
        disp.isOnline = true;

        AudioMixer::AudioEndpointDescriptor spk{};
        spk.globalId = "mac::builtin";
        spk.hostId = "mac";
        spk.kind = AudioMixer::AudioEndpointKind::BuiltInSpeaker;
        spk.isOnline = true;

        std::vector<AudioMixer::AudioEndpointDescriptor> const catalog = { hp, disp, spk };

        int tested = 0;
        for (int micCase = 0; micCase < 3; ++micCase)
        {
            std::optional<std::string> activeMic = (micCase == 0) ? std::nullopt : std::optional<std::string>("mac::mic");
            bool const micMuted = (micCase == 1);
            bool const micCapturing = (micCase == 2);

            for (int outCase = 0; outCase < 4; ++outCase)
            {
                std::map<std::string, AudioMixer::VolumeMuteState> outs;
                outs[hp.globalId] = { 40, 40, true, {} };
                outs[disp.globalId] = { 40, 40, true, {} };
                outs[spk.globalId] = { 40, 40, true, {} };

                bool hasLoudspeaker = false;
                if (outCase == 1)
                {
                    outs[hp.globalId].muted = false;
                }
                else if (outCase == 2)
                {
                    outs[hp.globalId].muted = false;
                    outs[disp.globalId].muted = false;
                    hasLoudspeaker = true;
                }
                else if (outCase == 3)
                {
                    outs[spk.globalId].muted = false;
                    hasLoudspeaker = true;
                }

                for (int settingOn = 0; settingOn < 2; ++settingOn)
                {
                    bool const expected = micCapturing && hasLoudspeaker && (settingOn == 1);
                    bool const actual = AudioMixer::StateReducer::ShouldActivateAec3(
                        activeMic, micMuted, catalog, outs, settingOn == 1);
                    EXPECT_EQ(actual, expected);
                    ++tested;
                }
            }
        }
        EXPECT_EQ(tested, 24);
    }

    // 8. ReplayWindow 512 滑动防重放与 DtxDetector 静音停发/心跳状态机
    void TestReplayWindowAndDtx()
    {
        AudioMixer::ReplayWindow rw;
        EXPECT_TRUE(rw.Accept(100));
        EXPECT_TRUE(!rw.Accept(100)); // 重复包拒绝
        EXPECT_TRUE(rw.Accept(105));
        EXPECT_TRUE(rw.Accept(102)); // 乱序合法包接受
        EXPECT_TRUE(!rw.Accept(102));
        EXPECT_TRUE(rw.Accept(700));
        EXPECT_TRUE(!rw.Accept(101)); // 超过 512 窗口的过期包拒绝

        AudioMixer::DtxDetector dtx;
        std::vector<float> buf(480, 0.0f);
        // 连续 100 帧静音 -> SendAudio
        for (int i = 0; i < 100; ++i)
        {
            std::fill(buf.begin(), buf.end(), 0.0001f);
            EXPECT_EQ(dtx.ProcessFrame(buf.data(), buf.size()), AudioMixer::DtxAction::SendAudio);
        }
        // 第 101..103 帧 -> 3 帧余弦淡出
        for (int i = 0; i < 3; ++i)
        {
            std::fill(buf.begin(), buf.end(), 0.0001f);
            EXPECT_EQ(dtx.ProcessFrame(buf.data(), buf.size()), AudioMixer::DtxAction::SendAudio);
        }
        EXPECT_TRUE(dtx.IsSleeping());
        // 休眠后前 199 帧 Suppress，第 200 帧 SendHeartbeat
        for (int i = 0; i < 199; ++i)
        {
            std::fill(buf.begin(), buf.end(), 0.0f);
            EXPECT_EQ(dtx.ProcessFrame(buf.data(), buf.size()), AudioMixer::DtxAction::Suppress);
        }
        std::fill(buf.begin(), buf.end(), 0.0f);
        EXPECT_EQ(dtx.ProcessFrame(buf.data(), buf.size()), AudioMixer::DtxAction::SendHeartbeat);

        // 有声突发立刻唤醒
        std::fill(buf.begin(), buf.end(), 0.1f);
        EXPECT_EQ(dtx.ProcessFrame(buf.data(), buf.size()), AudioMixer::DtxAction::SendAudio);
        EXPECT_TRUE(!dtx.IsSleeping());
    }

    // 9. SPSC RingBuffer 无锁读写回绕与水位精度
    void TestSpscRingBuffer()
    {
        AudioMixer::SpscAudioRingBuffer ring(512, 2, 48000.0);
        EXPECT_EQ(ring.CapacityFrames(), 512u);
        EXPECT_EQ(ring.AvailableFrames(), 0u);

        std::vector<float> in(300 * 2);
        for (size_t i = 0; i < in.size(); ++i) in[i] = static_cast<float>(i) * 0.001f;

        EXPECT_EQ(ring.WriteFrames(in.data(), 300), 300u);
        EXPECT_NEAR(ring.LevelMs(), 300.0 * 1000.0 / 48000.0, 1e-4);

        std::vector<float> out(300 * 2, 0.0f);
        EXPECT_EQ(ring.ReadFrames(out.data(), 150), 150u);
        EXPECT_EQ(ring.AvailableFrames(), 150u);

        // 再次写入触发环形缓冲区跨越末尾回绕
        EXPECT_EQ(ring.WriteFrames(in.data(), 350), 350u);
        EXPECT_EQ(ring.AvailableFrames(), 500u);

        std::vector<float> verify(500 * 2, 0.0f);
        EXPECT_EQ(ring.ReadFrames(verify.data(), 500), 500u);
        EXPECT_EQ(ring.AvailableFrames(), 0u);
        EXPECT_NEAR(verify[0], in[150 * 2], 1e-6);
        EXPECT_NEAR(verify[150 * 2], in[0], 1e-6);
    }

    // 10. PI-ASRC ±100 ppm 600 秒收敛误差 < 1.5ms 且零欠载/零溢出
    void TestPiAsrcConvergence600s()
    {
        constexpr double kSr = 48000.0;
        constexpr size_t kOutFramesPerTick = 240; // 5 ms
        constexpr double kTargetMs = 15.0;
        constexpr int kTotalTicks = 120000;       // 600 s

        for (double ppm : { 100.0, -100.0 })
        {
            AudioMixer::SpscAudioRingBuffer ring(4096, 2, kSr);
            AudioMixer::PiAsrcResampler asrc(2, kSr, kTargetMs);

            // 预填充目标水位 15 ms (720 帧)
            size_t const prefill = static_cast<size_t>(kTargetMs * kSr / 1000.0);
            std::vector<float> initBuf(prefill * 2, 0.0f);
            ring.WriteFrames(initBuf.data(), prefill);

            double producerAccum = 0.0;
            double const inFramesPerTick = static_cast<double>(kOutFramesPerTick) * (1.0 + ppm * 1.0e-6);
            double phaseSin = 0.0;
            double const omega = 2.0 * 3.14159265358979323846 * 1000.0 / kSr;

            std::vector<float> prodBuf(300 * 2);
            std::vector<float> outBuf(kOutFramesPerTick * 2);
            uint64_t overflowCount = 0;

            for (int tick = 0; tick < kTotalTicks; ++tick)
            {
                producerAccum += inFramesPerTick;
                size_t const toProduce = static_cast<size_t>(std::floor(producerAccum));
                producerAccum -= static_cast<double>(toProduce);

                for (size_t i = 0; i < toProduce; ++i)
                {
                    float const s = 0.5f * static_cast<float>(std::sin(phaseSin));
                    phaseSin += omega;
                    prodBuf[i * 2 + 0] = s;
                    prodBuf[i * 2 + 1] = s;
                }
                size_t const written = ring.WriteFrames(prodBuf.data(), toProduce);
                if (written < toProduce) ++overflowCount;

                asrc.ProcessFromRing(ring, outBuf.data(), kOutFramesPerTick, true);
            }

            EXPECT_EQ(overflowCount, 0u);
            EXPECT_EQ(asrc.UnderrunCount(), 0u);
            EXPECT_NEAR(ring.LevelMs(), kTargetMs, 1.5);
            EXPECT_NEAR(asrc.CurrentRatioPpm(), ppm, 15.0);
        }
    }

    // 11. LinearGainRamp 5ms 斜坡与 SoftKneeLimiter 防削波及 <=0.891 恒等透传
    void TestGainRampAndSoftLimiter()
    {
        AudioMixer::LinearGainRamp ramp(0.0f, 240);
        ramp.SetTarget(1.0f, 240);
        std::vector<float> ones(240 * 2, 1.0f);
        ramp.ProcessInPlace(ones.data(), 240, 2);
        EXPECT_NEAR(ones[0], 1.0f / 240.0f, 1e-4);
        EXPECT_NEAR(ones[119 * 2], 0.5f, 1e-2);
        EXPECT_NEAR(ones[239 * 2], 1.0f, 1e-5);
        EXPECT_TRUE(!ramp.IsRamping());

        AudioMixer::SoftKneeLimiter limiter(48000.0);
        // <= 0.891 恒等透传
        std::vector<float> quiet(240 * 2);
        for (size_t i = 0; i < quiet.size(); ++i)
        {
            quiet[i] = 0.80f * static_cast<float>(std::sin(static_cast<double>(i) * 0.1));
        }
        auto quietCopy = quiet;
        limiter.ProcessInPlace(quiet.data(), 240, 2);
        for (size_t i = 0; i < quiet.size(); ++i)
        {
            EXPECT_NEAR(quiet[i], quietCopy[i], 1e-7);
        }

        // 两路满幅 1.0f 同相正弦叠加（峰值 2.0f）-> 严格限制在 [-0.989f, +0.989f]
        limiter.Reset();
        std::vector<float> hot(480 * 2);
        for (size_t i = 0; i < 480; ++i)
        {
            float const s = 2.0f * static_cast<float>(std::sin(2.0 * 3.14159265358979323846 * 440.0 * static_cast<double>(i) / 48000.0));
            hot[i * 2 + 0] = s;
            hot[i * 2 + 1] = -s;
        }
        limiter.ProcessInPlace(hot.data(), 480, 2);
        float maxAbs = 0.0f;
        for (float v : hot)
        {
            EXPECT_TRUE(std::isfinite(v));
            float const a = std::fabs(v);
            if (a > maxAbs) maxAbs = a;
            EXPECT_TRUE(a <= AudioMixer::SoftKneeLimiter::kCeiling + 1e-6f);
        }
        EXPECT_TRUE(maxAbs > 0.891f);
    }

    // 12. preMuteVolume == 0 往返与解除静音安全恢复默认音量（70% / 60% / 40%）
    void TestPreMuteVolumeZeroRoundTripAndSafeRestore()
    {
        // 0x42 AudioMixerStateSync 往返必须保留 preMuteVolume == 0（不再误钳位为 1）
        AudioMixer::AudioMixerStateSyncPacket sync{};
        sync.stateEpoch = 21;
        sync.writerHostId = "win-host";
        sync.micStates["win-host::mic1"] = { 0, 0, true, { 1, "win-host" } };
        sync.hostStates["win-host"] = { 0, 0, true, { 2, "win-host" } };
        sync.outputStates["win-host::spk1"] = { 0, 0, true, { 3, "win-host" } };

        auto parsedSync = AudioMixer::ParseAudioMixerStateSync(AudioMixer::SerializeAudioMixerStateSync(sync));
        EXPECT_TRUE(parsedSync.has_value());
        EXPECT_EQ(parsedSync->micStates["win-host::mic1"].preMuteVolume, 0);
        EXPECT_EQ(parsedSync->hostStates["win-host"].preMuteVolume, 0);
        EXPECT_EQ(parsedSync->outputStates["win-host::spk1"].preMuteVolume, 0);

        // 0x43 AudioTileMutation 往返 + StateReducer::ApplyTileMutation 保留 preMuteVolume == 0
        AudioMixer::AudioTileMutationPacket mut{};
        mut.entityKind = "output";
        mut.entityId = "win-host::spk2";
        mut.volume = 0;
        mut.preMuteVolume = 0;
        mut.muted = true;
        mut.lamportSeq = 4;
        mut.writerHostId = "win-host";

        auto parsedMut = AudioMixer::ParseAudioTileMutation(AudioMixer::SerializeAudioTileMutation(mut));
        EXPECT_TRUE(parsedMut.has_value());
        EXPECT_EQ(parsedMut->preMuteVolume, 0);

        AudioMixer::DistributedAudioMixerState st{};
        st.micStates = parsedSync->micStates;
        st.hostSources = parsedSync->hostStates;
        st.outputDevices = parsedSync->outputStates;
        EXPECT_TRUE(AudioMixer::StateReducer::ApplyTileMutation(st, *parsedMut));
        EXPECT_EQ(st.outputDevices["win-host::spk2"].preMuteVolume, 0);

        // 解除静音时因 preMuteVolume == 0，按角色安全回退至 70% / 60% / 40%
        AudioMixer::StateReducer::ToggleMicMute(st, "win-host::mic1", { 5, "win-host" });
        EXPECT_TRUE(!st.micStates["win-host::mic1"].muted);
        EXPECT_EQ(st.micStates["win-host::mic1"].volume, AudioMixer::kDefaultMicRestoreVolume);

        AudioMixer::StateReducer::ToggleHostMute(st, "win-host", { 6, "win-host" });
        EXPECT_TRUE(!st.hostSources["win-host"].muted);
        EXPECT_EQ(st.hostSources["win-host"].volume, AudioMixer::kDefaultHostRestoreVolume);

        AudioMixer::StateReducer::ToggleOutputMute(st, "win-host::spk1", { 7, "win-host" });
        EXPECT_TRUE(!st.outputDevices["win-host::spk1"].muted);
        EXPECT_EQ(st.outputDevices["win-host::spk1"].volume, AudioMixer::kDefaultOutputRestoreVolume);

        // 统一音量静音键恢复 lastActiveOutputSet 中 preMuteVolume == 0 的设备也安全回退 40%
        AudioMixer::AudioEndpointDescriptor spk2{};
        spk2.globalId = "win-host::spk2";
        spk2.hostId = "win-host";
        spk2.isInput = false;
        spk2.kind = AudioMixer::AudioEndpointKind::BuiltInSpeaker;
        spk2.isOnline = true;
        st.outputDevices["win-host::spk1"].muted = true;
        st.lastActiveOutputSet = { "win-host::spk2" };
        int const restored = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            st, { spk2 }, "mute", 0, { 8, "win-host" });
        EXPECT_EQ(restored, 1);
        EXPECT_TRUE(!st.outputDevices["win-host::spk2"].muted);
        EXPECT_EQ(st.outputDevices["win-host::spk2"].volume, AudioMixer::kDefaultOutputRestoreVolume);
    }

    // 13. 非对称会话密钥（发送用 localKey、接收用对端 0x40 通告的 peerKey）MDA1 双向编解码互验
    void TestAsymmetricSessionKeyUdpFraming()
    {
        auto winLocalKeyOpt = PeerProtocol::HexToFixedBytes<AudioMixer::kSessionKeyBytes>("11223344556677889900aabbccddeeff");
        auto macLocalKeyOpt = PeerProtocol::HexToFixedBytes<AudioMixer::kSessionKeyBytes>("ffeeddccbbaa00998877665544332211");
        EXPECT_TRUE(winLocalKeyOpt.has_value());
        EXPECT_TRUE(macLocalKeyOpt.has_value());
        auto const& winLocalKey = *winLocalKeyOpt;
        auto const& macLocalKey = *macLocalKeyOpt;
        EXPECT_TRUE(winLocalKey != macLocalKey);

        // 模拟 0x40 握手：Win -> Mac 告知 winLocalKey，Mac -> Win 告知 macLocalKey
        uint32_t const winShortId = AudioMixer::DeriveHostShortId("win-host-uuid");
        uint32_t const macShortId = AudioMixer::DeriveHostShortId("mac-host-uuid");
        auto const& macKnownPeerKeyForWin = winLocalKey;
        auto const& winKnownPeerKeyForMac = macLocalKey;

        int16_t const pcmSamples[8] = { 100, -200, 300, -400, 500, -600, 700, -800 };
        auto const payload = AudioMixer::Int16ToPcm16Le(pcmSamples, 8);

        // 方向 1：Win 使用 winLocalKey 签名出站系统音帧；Mac 使用 macKnownPeerKeyForWin 验签成功，用 macLocalKey 验签必须拒绝
        AudioMixer::AudioUdpFrameHeader winHdr{};
        winHdr.channels = 2;
        winHdr.streamKind = AudioMixer::AudioStreamKind::HostSystemAudio;
        winHdr.frameSamples = 4;
        winHdr.sourceHostShortId = winShortId;
        winHdr.seq = 17;
        winHdr.captureMonotonicUs = 123456789ull;
        auto const winWire = AudioMixer::EncodeUdpFrame(winHdr, payload.data(), payload.size(), winLocalKey);

        AudioMixer::AudioUdpFrameHeader decHdr{};
        std::vector<uint8_t> decPayload;
        EXPECT_TRUE(AudioMixer::DecodeUdpFrame(winWire.data(), winWire.size(), macKnownPeerKeyForWin, decHdr, decPayload));
        EXPECT_EQ(decHdr.sourceHostShortId, winShortId);
        EXPECT_EQ(decHdr.seq, 17u);
        EXPECT_EQ(decPayload, payload);
        EXPECT_TRUE(!AudioMixer::DecodeUdpFrame(winWire.data(), winWire.size(), macLocalKey, decHdr, decPayload));

        // 方向 2：Mac 使用 macLocalKey 签名出站主麦帧；Win 使用 winKnownPeerKeyForMac 验签成功，用 winLocalKey 验签必须拒绝
        AudioMixer::AudioUdpFrameHeader macHdr{};
        macHdr.channels = 1;
        macHdr.streamKind = AudioMixer::AudioStreamKind::GlobalActiveMic;
        macHdr.frameSamples = 8;
        macHdr.sourceHostShortId = macShortId;
        macHdr.seq = 29;
        macHdr.captureMonotonicUs = 987654321ull;
        auto const macWire = AudioMixer::EncodeUdpFrame(macHdr, payload.data(), payload.size(), macLocalKey);

        EXPECT_TRUE(AudioMixer::DecodeUdpFrame(macWire.data(), macWire.size(), winKnownPeerKeyForMac, decHdr, decPayload));
        EXPECT_EQ(decHdr.sourceHostShortId, macShortId);
        EXPECT_EQ(decHdr.streamKind, AudioMixer::AudioStreamKind::GlobalActiveMic);
        EXPECT_EQ(decHdr.seq, 29u);
        EXPECT_EQ(decPayload, payload);
        EXPECT_TRUE(!AudioMixer::DecodeUdpFrame(macWire.data(), macWire.size(), winLocalKey, decHdr, decPayload));
    }
} // namespace

int main()
{
    std::cout << "Running MiDisplay Windows C++20 AudioMixerTests...\n";
    RunTest("GoldenHexVectorsAndMtu", TestGoldenHexVectorsAndMtu);
    RunTest("ControlPlaneJsonRoundTrip", TestControlPlaneJsonRoundTrip);
    RunTest("TrayProtocolPodAndCommandBounds", TestTrayProtocolPodAndCommandBounds);
    RunTest("CascadeGainAntiDoubleAttenuation", TestCascadeGainAntiDoubleAttenuation);
    RunTest("ScrubGestureLwwAndStateReducer", TestScrubGestureLwwAndStateReducer);
    RunTest("HeadphoneDisconnectAntiEmbarrassment", TestHeadphoneDisconnectAntiEmbarrassment);
    RunTest("Aec3TruthTable24Combinations", TestAec3TruthTable24Combinations);
    RunTest("ReplayWindowAndDtx", TestReplayWindowAndDtx);
    RunTest("SpscRingBuffer", TestSpscRingBuffer);
    RunTest("PiAsrcConvergence600s", TestPiAsrcConvergence600s);
    RunTest("GainRampAndSoftLimiter", TestGainRampAndSoftLimiter);
    RunTest("PreMuteVolumeZeroRoundTripAndSafeRestore", TestPreMuteVolumeZeroRoundTripAndSafeRestore);
    RunTest("AsymmetricSessionKeyUdpFraming", TestAsymmetricSessionKeyUdpFraming);

    std::cout << "Summary: " << g_passed << " passed, " << g_failed << " failed.\n";
    return (g_failed == 0) ? 0 : 1;
}
