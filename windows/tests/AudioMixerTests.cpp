#include "AudioDspPipeline.h"
#include "AudioMixerEngine.h"
#include "AudioMixerProtocol.h"
#include "Config.h"
#include "DiagnosticReportBuilder.h"
#include "PeerProtocol.h"
#include "RustAudioSyncBridge.h"
#include "RustSynergyBridge.h"
#include "SystemDisplay.h"
#include "TrayProtocol.h"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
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
        sync.outputRoutes[spk.globalId] = { hello.hostId, "mac-host-01" };
        sync.outputRouteStamps[spk.globalId] = { 11, hello.hostId };
        sync.hasExplicitOutputRoutes = true;
        auto syncParsed = AudioMixer::ParseAudioMixerStateSync(AudioMixer::SerializeAudioMixerStateSync(sync));
        EXPECT_TRUE(syncParsed.has_value());
        EXPECT_TRUE(syncParsed->hasExplicitOutputRoutes);
        EXPECT_EQ(*syncParsed, sync);

        // 0x43 AudioTileMutation (output + outputRoute)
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

        AudioMixer::AudioTileMutationPacket routeMut{};
        routeMut.entityKind = "outputRoute";
        routeMut.entityId = spk.globalId;
        routeMut.volume = 0;
        routeMut.preMuteVolume = 0;
        routeMut.muted = false;
        routeMut.enabled = true;
        routeMut.routedHostIds = std::vector<std::string>{ "mac-host-01", hello.hostId };
        routeMut.lamportSeq = 12;
        routeMut.writerHostId = hello.hostId;
        auto routeMutParsed = AudioMixer::ParseAudioTileMutation(AudioMixer::SerializeAudioTileMutation(routeMut));
        EXPECT_TRUE(routeMutParsed.has_value());
        EXPECT_TRUE(routeMutParsed->routedHostIds.has_value());
        EXPECT_EQ(*routeMutParsed->routedHostIds, AudioMixer::NormalizeRoutedHostIds(*routeMut.routedHostIds));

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
        static_assert(std::is_standard_layout_v<TrayProtocol::Snapshot>);
        static_assert(std::is_standard_layout_v<TrayProtocol::AudioMixerCommandPayload>);
        static_assert(std::is_standard_layout_v<TrayProtocol::AudioMicSlot>);
        static_assert(std::is_standard_layout_v<TrayProtocol::AudioHostSlot>);
        static_assert(std::is_standard_layout_v<TrayProtocol::AudioOutputSlot>);

        EXPECT_EQ(TrayProtocol::AudioMixerCommandId, static_cast<ULONG_PTR>(4));
        EXPECT_EQ(TrayProtocol::MaxAudioMics, 12);
        EXPECT_EQ(TrayProtocol::MaxAudioHosts, 6);
        EXPECT_EQ(TrayProtocol::MaxAudioOutputs, 16);

        // View::SettingsAudio 严格位于 SettingsSynergy 后、Hud 前
        EXPECT_TRUE(static_cast<int>(TrayProtocol::View::SettingsAudio) > static_cast<int>(TrayProtocol::View::SettingsSynergy));
        EXPECT_TRUE(static_cast<int>(TrayProtocol::View::SettingsAudio) < static_cast<int>(TrayProtocol::View::Hud));

        EXPECT_EQ(static_cast<int>(TrayProtocol::AudioRouterViewMode::Tape), 0);
        EXPECT_EQ(static_cast<int>(TrayProtocol::AudioRouterViewMode::Matrix), 1);
        EXPECT_EQ(static_cast<int>(TrayProtocol::AudioRouterViewMode::Dial), 2);

        EXPECT_EQ(static_cast<int>(TrayProtocol::AudioUiOp::ToggleOutputHostRoute), 9);
        EXPECT_EQ(static_cast<int>(TrayProtocol::AudioUiOp::SetOutputHostRoute), 10);
        EXPECT_EQ(static_cast<int>(TrayProtocol::AudioUiOp::DisconnectAllOutputRoutes), 11);
        EXPECT_EQ(static_cast<int>(TrayProtocol::AudioUiOp::SelectFocusedOutput), 12);
        EXPECT_EQ(static_cast<int>(TrayProtocol::AudioUiOp::SetMasterOutputVolume), 13);
        EXPECT_EQ(static_cast<int>(TrayProtocol::AudioUiOp::ToggleMasterOutputMute), 14);
        EXPECT_EQ(static_cast<int>(TrayProtocol::AudioUiOp::BeginMasterOutputDrag), 15);

        // 所有新增命令严格位于 Refresh..Exit 区间且 < Exit
        auto const checkInRange = [](TrayProtocol::Command cmd) {
            return static_cast<UINT>(cmd) >= static_cast<UINT>(TrayProtocol::Command::Refresh)
                && static_cast<UINT>(cmd) < static_cast<UINT>(TrayProtocol::Command::Exit);
        };
        EXPECT_TRUE(checkInRange(TrayProtocol::Command::SetShowAudioMixer));
        EXPECT_TRUE(checkInRange(TrayProtocol::Command::SetAutoSpeakerAec));
        EXPECT_TRUE(checkInRange(TrayProtocol::Command::ToggleAllAudioHosts));
        EXPECT_TRUE(checkInRange(TrayProtocol::Command::SetAudioExpandedColumn));
        EXPECT_TRUE(checkInRange(TrayProtocol::Command::SetAudioRouterViewMode));
        EXPECT_TRUE(checkInRange(TrayProtocol::Command::SetAudioMicExpanded));
        EXPECT_TRUE(checkInRange(TrayProtocol::Command::RescanVirtualMic));
        EXPECT_TRUE(checkInRange(TrayProtocol::Command::SetAudioRouterExpanded));

        TrayProtocol::AudioMixerCommandPayload cmdPayload{};
        EXPECT_EQ(sizeof(cmdPayload.secondaryId), 48u);
        EXPECT_EQ(cmdPayload.secondaryId[0], '\0');

        TrayProtocol::AudioOutputSlot outSlot{};
        EXPECT_EQ(outSlot.routedHostsMask, 0u);
        EXPECT_TRUE(!outSlot.isDefaultSystemOutput);

        TrayProtocol::Snapshot snap{};
        EXPECT_TRUE(snap.showAudioMixerInPanel);
        EXPECT_TRUE(snap.autoSpeakerAecEnabled);
        EXPECT_TRUE(!snap.aecCurrentlyActive);
        EXPECT_EQ(snap.audioExpandedColumn, 0);
        EXPECT_EQ(snap.audioViewMode, TrayProtocol::AudioRouterViewMode::Tape);
        EXPECT_TRUE(!snap.audioRouterExpanded);
        EXPECT_TRUE(snap.audioMicExpanded);
        EXPECT_EQ(snap.audioFocusedOutputId[0], '\0');
        EXPECT_EQ(snap.localVirtualMicName[0], '\0');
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

        // 单选互斥换麦：保留用户预设静音态；未初始化麦默认 70%/非静音；未静音但音量为 0 自动恢复 70%
        AudioMixer::DistributedAudioMixerState st{};
        st.micStates["mac::mic1"] = { 0, 0, true, { 1, "mac" } };
        bool const revealed = AudioMixer::StateReducer::SelectActiveMic(st, "mac::mic1", { 2, "mac" });
        EXPECT_TRUE(revealed);
        EXPECT_EQ(*st.activeMicGlobalId, "mac::mic1");
        EXPECT_TRUE(st.micStates["mac::mic1"].muted);

        AudioMixer::StateReducer::SelectActiveMic(st, "mac::micFresh", { 3, "mac" });
        EXPECT_EQ(*st.activeMicGlobalId, "mac::micFresh");
        EXPECT_EQ(st.micStates["mac::micFresh"].volume, 70);
        EXPECT_EQ(st.micStates["mac::micFresh"].preMuteVolume, 70);
        EXPECT_TRUE(!st.micStates["mac::micFresh"].muted);

        st.micStates["mac::micZeroUnmuted"] = { 0, 55, false, { 3, "mac" } };
        AudioMixer::StateReducer::SelectActiveMic(st, "mac::micZeroUnmuted", { 4, "mac" });
        EXPECT_EQ(st.micStates["mac::micZeroUnmuted"].volume, 55);
        EXPECT_TRUE(!st.micStates["mac::micZeroUnmuted"].muted);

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
        st.outputDevices["mac::builtin"] = { 50, 50, false, { 1, "mac" } };
        st.outputRoutes["mac::airpods"] = { "mac", "win" };
        st.outputRouteStamps["mac::airpods"] = { 1, "mac" };
        st.outputRoutes["mac::builtin"] = {};
        st.outputRouteStamps["mac::builtin"] = { 0, "" };

        auto guard = AudioMixer::StateReducer::HandleOutputDisconnected(
            st, catalog, "mac::airpods", { 2, "mac" }, { "mac", "win" });
        EXPECT_TRUE(guard.wasPersonalHeadphone);
        EXPECT_TRUE(guard.shouldEngageLocalMuteGuard);
        EXPECT_EQ(guard.remainingActiveOutputsOnHost, 0);
        EXPECT_TRUE(!catalog[0].isOnline);
        EXPECT_TRUE(catalog[0].isSuspendedByDisconnect);
        EXPECT_TRUE(st.outputDevices["mac::airpods"].muted);
        EXPECT_EQ(st.outputDevices["mac::airpods"].preMuteVolume, 40);
        // 耳机断连保留原有路由不清空，且严禁将耳机路由转移到内置扬声器
        EXPECT_EQ(st.outputRoutes["mac::airpods"], (std::vector<std::string>{ "mac", "win" }));
        EXPECT_TRUE(st.outputRoutes["mac::builtin"].empty());
    }

    // 7. AEC3 24 组合真值表（{无麦, 闭麦, 开麦} × {无输出, 仅AirPods, AirPods+27U, 仅扬声器} × {开, 关}）
    void TestAec3TruthTable24Combinations()
    {
        AudioMixer::AudioEndpointDescriptor mic{};
        mic.globalId = "mac::mic";
        mic.hostId = "mac";
        mic.isInput = true;
        mic.kind = AudioMixer::AudioEndpointKind::BuiltInMic;
        mic.isOnline = true;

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

        std::vector<AudioMixer::AudioEndpointDescriptor> const catalog = { mic, hp, disp, spk };
        std::vector<std::string> const onlineHosts = { "mac", "win" };

        int tested = 0;
        for (int micCase = 0; micCase < 3; ++micCase)
        {
            std::optional<std::string> activeMic = (micCase == 0) ? std::nullopt : std::optional<std::string>("mac::mic");
            bool const micMuted = (micCase == 1);
            bool const micCapturing = (micCase == 2);

            for (int outCase = 0; outCase < 4; ++outCase)
            {
                AudioMixer::DistributedAudioMixerState st{};
                st.activeMicGlobalId = activeMic;
                st.micStates["mac::mic"] = { 70, 70, micMuted, { 1, "mac" } };
                st.micReceivers["mac"] = true;
                st.hostSources["mac"] = { 100, 100, false, { 1, "mac" } };
                st.hostSources["win"] = { 100, 100, false, { 1, "win" } };
                st.outputDevices[hp.globalId] = { 40, 40, true, {} };
                st.outputDevices[disp.globalId] = { 40, 40, true, {} };
                st.outputDevices[spk.globalId] = { 40, 40, true, {} };

                bool hasLoudspeaker = false;
                if (outCase == 1)
                {
                    st.outputDevices[hp.globalId].muted = false;
                    st.outputRoutes[hp.globalId] = { "mac" };
                }
                else if (outCase == 2)
                {
                    st.outputDevices[hp.globalId].muted = false;
                    st.outputRoutes[hp.globalId] = { "mac" };
                    st.outputDevices[disp.globalId].muted = false;
                    st.outputRoutes[disp.globalId] = { "win" };
                    hasLoudspeaker = true;
                }
                else if (outCase == 3)
                {
                    st.outputDevices[spk.globalId].muted = false;
                    st.outputRoutes[spk.globalId] = { "mac" };
                    hasLoudspeaker = true;
                }

                for (int settingOn = 0; settingOn < 2; ++settingOn)
                {
                    bool const expected = micCapturing && hasLoudspeaker && (settingOn == 1);
                    bool const actual = AudioMixer::StateReducer::ShouldActivateAec3(
                        st, catalog, onlineHosts, settingOn == 1);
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
        st.outputRoutes["win-host::spk2"] = { "win-host" };
        st.lastActiveOutputSet = { "win-host::spk2" };
        int const restored = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            st, { spk2 }, { "win-host" }, "mute", 0, { 8, "win-host" });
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

    // 14. 指数退避（2s->4s->8s->16s->32s 上限）、MinRemainingCooldownMs 定时唤醒与热拔插/唤醒重置
    void TestExponentialBackoffAndWakeReset()
    {
        AudioMixer::AudioFailureBackoffTracker tracker;
        std::string const keyA = "render::hdmi-1";
        std::string const keyB = "loopback";
        uint64_t t = 10000u;

        EXPECT_TRUE(tracker.CanAttempt(keyA, t));

        uint64_t const expectedCooldowns[6] = { 2000u, 4000u, 8000u, 16000u, 32000u, 32000u };
        for (int i = 0; i < 6; ++i)
        {
            auto const out = tracker.RecordFailure(keyA, t);
            EXPECT_EQ(out.failureCount, i + 1);
            EXPECT_EQ(out.cooldownMs, expectedCooldowns[i]);
            EXPECT_EQ(out.nextAllowedMs, t + expectedCooldowns[i]);
            EXPECT_TRUE(!tracker.CanAttempt(keyA, t + expectedCooldowns[i] - 1u));
            EXPECT_TRUE(tracker.CanAttempt(keyA, t + expectedCooldowns[i]));
            t += expectedCooldowns[i];
        }

        // 多键最小剩余冷却时间计算
        tracker.ResetAll();
        (void)tracker.RecordFailure(keyA, 1000u); // nextAllowed = 3000 (rem 2000)
        (void)tracker.RecordFailure(keyB, 1500u); // nextAllowed = 3500 (rem 2500)
        (void)tracker.RecordFailure(keyA, 1500u); // nextAllowed = 5500 (rem 4000)
        auto const minRem = tracker.MinRemainingCooldownMs({ keyA, keyB }, 2000u);
        EXPECT_TRUE(minRem.has_value());
        EXPECT_EQ(*minRem, 1500u); // keyB 3500 - 2000 = 1500

        // 单键热拔插重置
        tracker.Reset(keyB);
        EXPECT_TRUE(tracker.CanAttempt(keyB, 2000u));
        EXPECT_EQ(tracker.FailureCount(keyB), 0);
        auto const minRemAfterReset = tracker.MinRemainingCooldownMs({ keyA, keyB }, 2000u);
        EXPECT_TRUE(minRemAfterReset.has_value());
        EXPECT_EQ(*minRemAfterReset, 3500u);

        // 系统唤醒全量重置
        tracker.ResetAll();
        EXPECT_TRUE(tracker.CanAttempt(keyA, 2000u));
        EXPECT_EQ(tracker.FailureCount(keyA), 0);
        EXPECT_TRUE(!tracker.MinRemainingCooldownMs({ keyA, keyB }, 2000u).has_value());
    }

    // 15. HRESULT 格式化与 15s 日志节流器（首错放行、重复折叠、错误码跳变穿透、恢复重置）
    void TestAudioHResultFormatterAndLogThrottler()
    {
        EXPECT_EQ(AudioMixer::FormatAudioHResult(0x88890004u), "0x88890004 (AUDCLNT_E_DEVICE_INVALIDATED)");
        EXPECT_EQ(AudioMixer::FormatAudioHResult(0x8889000Fu), "0x8889000F (AUDCLNT_E_ENDPOINT_CREATE_FAILED)");
        EXPECT_EQ(AudioMixer::FormatAudioHResult(0x88890008u), "0x88890008 (AUDCLNT_E_UNSUPPORTED_FORMAT)");
        EXPECT_EQ(AudioMixer::FormatAudioHResult(0x8889000Au), "0x8889000A (AUDCLNT_E_DEVICE_IN_USE)");
        EXPECT_EQ(AudioMixer::FormatAudioHResult(0x80070005u), "0x80070005 (E_ACCESSDENIED)");
        EXPECT_EQ(AudioMixer::FormatAudioHResult(0x80070490u), "0x80070490 (E_NOTFOUND)");
        EXPECT_EQ(AudioMixer::FormatAudioHResult(0x00000102u), "0x00000102 (WAIT_TIMEOUT)");
        EXPECT_EQ(AudioMixer::FormatAudioHResult(0x1234ABCDu), "0x1234ABCD");

        AudioMixer::AudioLogThrottler throttler(15000u);
        std::string const key = "render::hdmi-1";
        std::string const errA = AudioMixer::FormatAudioHResult(0x8889000Fu);
        std::string const errB = AudioMixer::FormatAudioHResult(0x88890004u);

        // 首次放行
        auto d1 = throttler.ShouldLog(key, errA, 1000u);
        EXPECT_TRUE(d1.shouldEmit);
        EXPECT_EQ(d1.suppressedCount, 0u);

        // 15s 窗口内同错误码折叠计数
        auto d2 = throttler.ShouldLog(key, errA, 5000u);
        EXPECT_TRUE(!d2.shouldEmit);
        auto d3 = throttler.ShouldLog(key, errA, 15999u);
        EXPECT_TRUE(!d3.shouldEmit);

        // 窗口到期放行并附带 suppressed=2
        auto d4 = throttler.ShouldLog(key, errA, 16000u);
        EXPECT_TRUE(d4.shouldEmit);
        EXPECT_EQ(d4.suppressedCount, 2u);

        // 窗口内错误码跳变立即穿透放行
        auto d5 = throttler.ShouldLog(key, errA, 17000u);
        EXPECT_TRUE(!d5.shouldEmit);
        auto d6 = throttler.ShouldLog(key, errB, 17500u);
        EXPECT_TRUE(d6.shouldEmit);
        EXPECT_EQ(d6.suppressedCount, 1u);

        // 恢复后 ResetKey，下一次即使在同一秒内发生同错误码也立即放行
        throttler.ResetKey(key);
        auto d7 = throttler.ShouldLog(key, errB, 17600u);
        EXPECT_TRUE(d7.shouldEmit);
        EXPECT_EQ(d7.suppressedCount, 0u);
    }

    // 16. 高频并发路由世代合并（最新代胜出、旧代短路）与脏硬件音量过滤零冗余写
    void TestAsyncGenerationCoalescerAndDirtyHwVolume()
    {
        AudioMixer::CoalescedRoutingCoordinator coord;

        // 多线程并发提交 4 x 250 = 1000 次路由更新
        std::vector<std::thread> producers;
        for (int t = 0; t < 4; ++t)
        {
            producers.emplace_back([&coord]() {
                for (int i = 0; i < 250; ++i)
                {
                    (void)coord.SubmitRoutingUpdate();
                }
            });
        }
        for (auto& th : producers) th.join();

        EXPECT_EQ(coord.LatestGeneration(), 1000u);
        auto const consumed = coord.ConsumePendingGeneration();
        EXPECT_TRUE(consumed.has_value());
        EXPECT_EQ(*consumed, 1000u);
        EXPECT_TRUE(coord.IsGenerationCurrent(1000u));
        EXPECT_TRUE(!coord.IsGenerationCurrent(999u));
        EXPECT_TRUE(!coord.ConsumePendingGeneration().has_value());

        // 在途处理 gen=1000 时来了新一代 gen=1001 -> 旧代短路
        uint64_t const nextGen = coord.SubmitRoutingUpdate();
        EXPECT_EQ(nextGen, 1001u);
        EXPECT_TRUE(!coord.IsGenerationCurrent(1000u));
        EXPECT_TRUE(coord.IsGenerationCurrent(1001u));

        // 硬件音量脏检查与合并：同值零冗余写，高频改动仅保留最新值
        coord.SeedObservedHardwareState("uid-spk", 40, false);
        EXPECT_TRUE(!coord.EnqueueHardwareVolumeIfDirty("uid-spk", 40, false));
        EXPECT_TRUE(!coord.HasPendingHardwareWrites());

        EXPECT_TRUE(coord.EnqueueHardwareVolumeIfDirty("uid-spk", 55, false));
        EXPECT_TRUE(coord.EnqueueHardwareVolumeIfDirty("uid-spk", 62, false));
        EXPECT_TRUE(!coord.EnqueueHardwareVolumeIfDirty("uid-spk", 62, false));
        EXPECT_TRUE(coord.EnqueueHardwareVolumeIfDirty("uid-hp", 30, true));

        auto const writes = coord.TakePendingHardwareWrites();
        EXPECT_EQ(writes.size(), 2u);
        EXPECT_EQ(writes.at("uid-spk").volume0To100, 62);
        EXPECT_EQ(writes.at("uid-spk").muted, false);
        EXPECT_EQ(writes.at("uid-hp").volume0To100, 30);
        EXPECT_EQ(writes.at("uid-hp").muted, true);
        EXPECT_TRUE(!coord.HasPendingHardwareWrites());

        // 非 Win32 引擎路径基础生命周期 + NotifySystemWake + TriggerCatalogRefresh 冒烟验证
        AudioMixer::AudioMixerEngine engine;
        EXPECT_TRUE(engine.Start("win-test", "Windows", {}));
        engine.NotifySystemWake();
        engine.TriggerCatalogRefresh();
        EXPECT_TRUE(engine.SetEndpointHardwareVolume("win-test::uid-spk", 65, false));
        engine.EngageAntiEmbarrassmentMuteGuard();
        engine.Stop();
        EXPECT_TRUE(!engine.IsRunning());
    }

    // 17. 0x42 全量同步实体最大 lamportSeq 时钟推进 + 0x44 本机回环与滑窗去重
    void TestLamportClockSyncOnFullStatePacketAndStepDedup()
    {
        AudioMixer::AudioMixerStateSyncPacket pkt{};
        pkt.stateEpoch = 2; // stateEpoch 远小于实体 lamportSeq
        pkt.writerHostId = "mac-host";
        pkt.activeMicId = "mac-host::mic1";
        pkt.activeMicSelectionStamp = { 15, "mac-host" };
        pkt.micStates["mac-host::mic1"] = { 80, 80, false, { 42, "mac-host" } };
        pkt.micReceiverStamps["win-host"] = { 18, "mac-host" };
        pkt.hostStates["mac-host"] = { 100, 100, false, { 120, "mac-host" } };
        pkt.outputStates["mac-host::airpods"] = { 35, 35, false, { 95, "mac-host" } };
        pkt.outputRouteStamps["mac-host::airpods"] = { 155, "mac-host" };

        EXPECT_EQ(AudioMixer::MaxEntityLamportSeq(pkt), 155u);

        // 模拟本地接收 0x42 后推进 Lamport 时钟：新产出的 stamp 必须严格 > 155
        uint64_t localClock = 1u;
        localClock = std::max({ localClock, pkt.stateEpoch, AudioMixer::MaxEntityLamportSeq(pkt) });
        EXPECT_EQ(localClock, 155u);
        AudioMixer::EntityVersionStamp const nextStamp{ ++localClock, "win-host" };
        EXPECT_EQ(nextStamp.lamportSeq, 156u);
        EXPECT_TRUE(nextStamp > pkt.outputRouteStamps["mac-host::airpods"]);

        // 0x44 本机回环拒绝 + eventId 64 滑窗去重
        AudioMixer::AudioEventDedupWindow dedup;
        AudioMixer::AudioGlobalVolumeStepPacket selfStep{ "win-host", "up", 4, 1001u };
        EXPECT_TRUE(!AudioMixer::ShouldAcceptGlobalVolumeStep(selfStep, "win-host", dedup));

        AudioMixer::AudioGlobalVolumeStepPacket peerStep{ "mac-host", "up", 4, 1001u };
        EXPECT_TRUE(AudioMixer::ShouldAcceptGlobalVolumeStep(peerStep, "win-host", dedup));
        // 同 eventId 重复报文必须丢弃
        EXPECT_TRUE(!AudioMixer::ShouldAcceptGlobalVolumeStep(peerStep, "win-host", dedup));

        // 推进 64 个新 eventId 后，旧 eventId 滑出窗口可再次接收；窗口内最新仍去重
        for (uint64_t eid = 2000u; eid < 2064u; ++eid)
        {
            AudioMixer::AudioGlobalVolumeStepPacket s{ "mac-host", "down", 4, eid };
            EXPECT_TRUE(AudioMixer::ShouldAcceptGlobalVolumeStep(s, "win-host", dedup));
        }
        AudioMixer::AudioGlobalVolumeStepPacket recentDup{ "mac-host", "down", 4, 2063u };
        EXPECT_TRUE(!AudioMixer::ShouldAcceptGlobalVolumeStep(recentDup, "win-host", dedup));
        EXPECT_TRUE(AudioMixer::ShouldAcceptGlobalVolumeStep(peerStep, "win-host", dedup));
    }

    // 18. 外接屏原地匹配（消除 "display:<id>" 幽灵双卡片，保留真实 WASAPI platformUid 与 linkedDisplayKey）
    void TestInPlaceDisplaySpeakerCatalogBinding()
    {
        AudioMixer::AudioEndpointDescriptor builtIn{};
        builtIn.globalId = "win::wasapi-realtek-01";
        builtIn.hostId = "win";
        builtIn.platformUid = "wasapi-realtek-01";
        builtIn.displayName = "Speakers (Realtek Audio)";
        builtIn.kind = AudioMixer::AudioEndpointKind::BuiltInSpeaker;
        builtIn.gainMode = AudioMixer::OutputGainControlMode::OsEndpointHardware;

        AudioMixer::AudioEndpointDescriptor hdmiDisp{};
        hdmiDisp.globalId = "win::wasapi-hdmi-27u";
        hdmiDisp.hostId = "win";
        hdmiDisp.platformUid = "wasapi-hdmi-27u";
        hdmiDisp.displayName = "Redmi 27U (NVIDIA High Definition Audio)";
        hdmiDisp.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
        hdmiDisp.gainMode = AudioMixer::OutputGainControlMode::OsEndpointHardware;

        AudioMixer::AudioEndpointDescriptor ddcDisp{};
        ddcDisp.globalId = "win::wasapi-dp-dell";
        ddcDisp.hostId = "win";
        ddcDisp.platformUid = "wasapi-dp-dell";
        ddcDisp.displayName = "DELL U2723QE (AMD High Definition Audio)";
        ddcDisp.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
        ddcDisp.gainMode = AudioMixer::OutputGainControlMode::OsEndpointHardware;

        std::vector<AudioMixer::AudioEndpointDescriptor> outputs = { builtIn, hdmiDisp, ddcDisp };
        std::vector<AudioMixer::OnlineDisplaySpeakerTarget> displays = {
            { "XMI27B3-1234", "Redmi G Pro 27U", true, false, true, {}, {}, {}, false },
            { "DELA1B2-5678", "DELL U2723QE", false, true, true, {}, {}, {}, false }
        };

        size_t const bound = AudioMixer::BindDisplaySpeakersInPlace(outputs, displays);
        EXPECT_EQ(bound, 2u);
        // 绝不增加任何 "display:<id>" 幽灵卡片
        EXPECT_EQ(outputs.size(), 3u);

        // 内置扬声器保持不变
        EXPECT_EQ(outputs[0].platformUid, "wasapi-realtek-01");
        EXPECT_TRUE(!outputs[0].linkedDisplayKey.has_value());
        EXPECT_EQ(outputs[0].gainMode, AudioMixer::OutputGainControlMode::OsEndpointHardware);

        // Redmi 智能屏原地配对：保留真实 WASAPI platformUid 与 globalId，升级为 BLE/ADB + 非空 linkedDisplayKey
        EXPECT_EQ(outputs[1].platformUid, "wasapi-hdmi-27u");
        EXPECT_EQ(outputs[1].globalId, "win::wasapi-hdmi-27u");
        EXPECT_TRUE(outputs[1].linkedDisplayKey.has_value());
        EXPECT_EQ(*outputs[1].linkedDisplayKey, "XMI27B3-1234");
        EXPECT_EQ(outputs[1].gainMode, AudioMixer::OutputGainControlMode::SmartMonitorBleAdb);
        EXPECT_EQ(outputs[1].displayName, "Redmi G Pro 27U");

        // DDC 显示器原地配对：升级为 DDC VCP 0x62 + 非空 linkedDisplayKey
        EXPECT_EQ(outputs[2].platformUid, "wasapi-dp-dell");
        EXPECT_EQ(outputs[2].globalId, "win::wasapi-dp-dell");
        EXPECT_TRUE(outputs[2].linkedDisplayKey.has_value());
        EXPECT_EQ(*outputs[2].linkedDisplayKey, "DELA1B2-5678");
        EXPECT_EQ(outputs[2].gainMode, AudioMixer::OutputGainControlMode::DdcHardwareVcp62);

        // 唯一在线外接屏兜底规则：即使 WASAPI 名称只显示通用驱动名也能原地绑定
        AudioMixer::AudioEndpointDescriptor genericDp{};
        genericDp.globalId = "win::wasapi-generic-dp";
        genericDp.hostId = "win";
        genericDp.platformUid = "wasapi-generic-dp";
        genericDp.displayName = "NVIDIA High Definition Audio";
        genericDp.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
        genericDp.gainMode = AudioMixer::OutputGainControlMode::OsEndpointHardware;

        std::vector<AudioMixer::AudioEndpointDescriptor> singleOut = { genericDp };
        std::vector<AudioMixer::OnlineDisplaySpeakerTarget> singleDisp = {
            { "MON-ONLY-1", "Studio Monitor", false, false, true, {}, {}, {}, false }
        };
        EXPECT_EQ(AudioMixer::BindDisplaySpeakersInPlace(singleOut, singleDisp), 1u);
        EXPECT_EQ(singleOut.size(), 1u);
        EXPECT_EQ(singleOut[0].platformUid, "wasapi-generic-dp");
        EXPECT_TRUE(singleOut[0].linkedDisplayKey.has_value());
        EXPECT_EQ(*singleOut[0].linkedDisplayKey, "MON-ONLY-1");
        EXPECT_EQ(singleOut[0].gainMode, AudioMixer::OutputGainControlMode::PureSoftwareDigital);
    }

    // 19. 活跃期 30s 运行态遥测心跳（空闲静默零噪音、活跃输出准确增量与累计指标、复位重算）
    void TestTelemetryHeartbeatIdleSilentAndActiveDeltas()
    {
        AudioMixer::AudioTelemetryHeartbeatFormatter formatter;

        // 空闲直通且零流量/零丢包 -> 必须返回 std::nullopt
        AudioMixer::AudioTelemetrySnapshot idle{};
        idle.isDirectBypass = true;
        idle.silenceLevel = 0;
        idle.udpPort = 49530u;
        idle.activeRenderSlots = 0u;
        EXPECT_TRUE(!formatter.FormatIfActive(idle).has_value());

        // 活跃受管态：验证累计值与首次增量
        AudioMixer::AudioTelemetrySnapshot active1{};
        active1.isDirectBypass = false;
        active1.silenceLevel = 1;
        active1.udpPort = 49530u;
        active1.activeRenderSlots = 2u;
        active1.txPackets = 120u;
        active1.rxPackets = 95u;
        active1.txDtxHeartbeats = 5u;
        active1.rxAuthDrops = 3u;
        active1.rxUnknownPeerDrops = 1u;
        active1.plcFrames = 4u;
        active1.jitterMs = 2.75;
        active1.loopbackCallbacks = 500u;
        active1.loopbackNonZeroCallbacks = 320u;
        active1.renderUnderruns = 2u;
        active1.aecActive = true;

        auto const line1 = formatter.FormatIfActive(active1);
        EXPECT_TRUE(line1.has_value());
        EXPECT_TRUE(line1->find("[Audio] telemetry 30s:") == 0u);
        EXPECT_TRUE(line1->find("mode=managed") != std::string::npos);
        EXPECT_TRUE(line1->find("silenceLv=1") != std::string::npos);
        EXPECT_TRUE(line1->find("port=49530") != std::string::npos);
        EXPECT_TRUE(line1->find("sinks=2") != std::string::npos);
        EXPECT_TRUE(line1->find("txPkt=120(+120)") != std::string::npos);
        EXPECT_TRUE(line1->find("rxPkt=95(+95)") != std::string::npos);
        EXPECT_TRUE(line1->find("dtx=5") != std::string::npos);
        EXPECT_TRUE(line1->find("authDrop=3") != std::string::npos);
        EXPECT_TRUE(line1->find("unknownDrop=1") != std::string::npos);
        EXPECT_TRUE(line1->find("plc=4") != std::string::npos);
        EXPECT_TRUE(line1->find("jitterMs=2.75") != std::string::npos);
        EXPECT_TRUE(line1->find("loopbackNonZero=320/500") != std::string::npos);
        EXPECT_TRUE(line1->find("renderUnderrun=2") != std::string::npos);
        EXPECT_TRUE(line1->find("aec=1") != std::string::npos);

        // 第二次活跃快照：增量必须精确差分
        AudioMixer::AudioTelemetrySnapshot active2 = active1;
        active2.txPackets = 200u;
        active2.rxPackets = 150u;
        active2.txDtxHeartbeats = 8u;
        active2.rxAuthDrops = 4u;
        active2.plcFrames = 6u;
        active2.loopbackCallbacks = 900u;
        active2.loopbackNonZeroCallbacks = 610u;
        active2.renderUnderruns = 3u;
        active2.aecActive = false;

        auto const line2 = formatter.FormatIfActive(active2);
        EXPECT_TRUE(line2.has_value());
        EXPECT_TRUE(line2->find("txPkt=200(+80)") != std::string::npos);
        EXPECT_TRUE(line2->find("rxPkt=150(+55)") != std::string::npos);
        EXPECT_TRUE(line2->find("dtx=8") != std::string::npos);
        EXPECT_TRUE(line2->find("authDrop=4") != std::string::npos);
        EXPECT_TRUE(line2->find("plc=6") != std::string::npos);
        EXPECT_TRUE(line2->find("loopbackNonZero=610/900") != std::string::npos);
        EXPECT_TRUE(line2->find("renderUnderrun=3") != std::string::npos);
        EXPECT_TRUE(line2->find("aec=0") != std::string::npos);

        // 切回直通空闲且无新增包/丢包 -> 立即回到零噪音
        AudioMixer::AudioTelemetrySnapshot backToIdle = active2;
        backToIdle.isDirectBypass = true;
        backToIdle.activeRenderSlots = 0u;
        EXPECT_TRUE(!formatter.FormatIfActive(backToIdle).has_value());

        // 空闲期间出现新鉴权丢包 -> 不可吞掉，必须上报
        AudioMixer::AudioTelemetrySnapshot idleWithDrop = backToIdle;
        idleWithDrop.rxAuthDrops = 5u;
        auto const lineDrop = formatter.FormatIfActive(idleWithDrop);
        EXPECT_TRUE(lineDrop.has_value());
        EXPECT_TRUE(lineDrop->find("mode=bypass") != std::string::npos);
        EXPECT_TRUE(lineDrop->find("authDrop=5") != std::string::npos);

        // 复位后从零基准重算增量
        formatter.Reset();
        AudioMixer::AudioTelemetrySnapshot afterReset{};
        afterReset.isDirectBypass = false;
        afterReset.activeRenderSlots = 1u;
        afterReset.txPackets = 12u;
        afterReset.rxPackets = 7u;
        auto const lineReset = formatter.FormatIfActive(afterReset);
        EXPECT_TRUE(lineReset.has_value());
        EXPECT_TRUE(lineReset->find("txPkt=12(+12)") != std::string::npos);
        EXPECT_TRUE(lineReset->find("rxPkt=7(+7)") != std::string::npos);
    }

    // 20. [Audio] 日志前缀标准化（不重复拼装）与路由/0x45 变更去重辅助
    void TestAudioPrefixAndChangeDedupHelper()
    {
        EXPECT_EQ(AudioMixer::NormalizeAudioLogMessage("udpEngine start ok port=49530 dualStack=1"),
            "[Audio] udpEngine start ok port=49530 dualStack=1");
        EXPECT_EQ(AudioMixer::NormalizeAudioLogMessage("[Audio] already prefixed"),
            "[Audio] already prefixed");
        EXPECT_EQ(AudioMixer::NormalizeAudioLogMessage("[Audio]compact"),
            "[Audio]compact");
        EXPECT_EQ(AudioMixer::NormalizeAudioLogMessage(""),
            "[Audio] ");

        AudioMixer::AudioChangeDedupHelper routingDedup;
        EXPECT_TRUE(!routingDedup.HasLast());
        EXPECT_TRUE(routingDedup.ShouldEmit("routing changed: mode=bypass silenceLv=0 loopback=0 renderSlots=[] mic=none vmic=none peers=0"));
        EXPECT_TRUE(routingDedup.HasLast());
        EXPECT_TRUE(!routingDedup.ShouldEmit("routing changed: mode=bypass silenceLv=0 loopback=0 renderSlots=[] mic=none vmic=none peers=0"));
        EXPECT_TRUE(routingDedup.ShouldEmit("routing changed: mode=managed silenceLv=1 loopback=1 renderSlots=[spk1] mic=mic1 vmic=none peers=1"));
        EXPECT_TRUE(!routingDedup.ShouldEmit("routing changed: mode=managed silenceLv=1 loopback=1 renderSlots=[spk1] mic=mic1 vmic=none peers=1"));
        routingDedup.Reset();
        EXPECT_TRUE(!routingDedup.HasLast());
        EXPECT_TRUE(routingDedup.ShouldEmit("routing changed: mode=managed silenceLv=1 loopback=1 renderSlots=[spk1] mic=mic1 vmic=none peers=1"));

        AudioMixer::AudioChangeDedupHelper subDedup;
        EXPECT_TRUE(subDedup.ShouldEmit("peer=mac wantSys=1 wantMic=0"));
        EXPECT_TRUE(!subDedup.ShouldEmit("peer=mac wantSys=1 wantMic=0"));
        EXPECT_TRUE(subDedup.ShouldEmit("peer=mac wantSys=1 wantMic=1"));
        subDedup.Reset();
        EXPECT_TRUE(subDedup.ShouldEmit("peer=mac wantSys=1 wantMic=1"));
    }

    // 21. RC-1 + H1/H2/H3：IPv6 Link-Local scope 格式化/强校验、切网热更新与订阅端口保留
    void TestIpv6LinkLocalScopeFormattingAndValidation()
    {
        // 无 scope 的 fe80:: 必须被强拒绝（防止从错误网卡发往黑洞）
        EXPECT_TRUE(!AudioMixer::ValidateUdpTargetAddress(""));
        EXPECT_TRUE(!AudioMixer::ValidateUdpTargetAddress("fe80::cd7:3884:9aec:e673"));
        EXPECT_TRUE(!AudioMixer::ValidateUdpTargetAddress("FE80::1"));
        EXPECT_TRUE(!AudioMixer::ValidateUdpTargetAddress("fe80::cd7:3884:9aec:e673%0"));
        EXPECT_TRUE(!AudioMixer::ValidateUdpTargetAddress("fe80::cd7:3884:9aec:e673%"));

        // 带有效 scope 的 IPv6 Link-Local、全局 IPv6 与 IPv4 必须通过
        EXPECT_TRUE(AudioMixer::ValidateUdpTargetAddress("fe80::cd7:3884:9aec:e673%12"));
        EXPECT_TRUE(AudioMixer::ValidateUdpTargetAddress("fe80::55db:c740:12e1:bf15%en8"));
        EXPECT_TRUE(AudioMixer::ValidateUdpTargetAddress("2001:db8::1"));
        EXPECT_TRUE(AudioMixer::ValidateUdpTargetAddress("192.168.3.64"));
        EXPECT_TRUE(AudioMixer::ValidateUdpTargetAddress("169.254.12.34"));

        // FormatScopedUdpTarget 仅对缺 scope 的 fe80:: 追加 %scopeId，IPv4 与已有 scope 原样保持
        EXPECT_EQ(AudioMixer::FormatScopedUdpTarget("fe80::cd7:3884:9aec:e673", 12u),
            "fe80::cd7:3884:9aec:e673%12");
        EXPECT_EQ(AudioMixer::FormatScopedUdpTarget("fe80::cd7:3884:9aec:e673%7", 12u),
            "fe80::cd7:3884:9aec:e673%7");
        EXPECT_EQ(AudioMixer::FormatScopedUdpTarget("fe80::cd7:3884:9aec:e673", 0u),
            "fe80::cd7:3884:9aec:e673");
        EXPECT_EQ(AudioMixer::FormatScopedUdpTarget("192.168.3.64", 12u),
            "192.168.3.64");

        // H3 + H1：0x45 订阅先于 0x40 到达，随后 ConfigurePeerSession 与 UpdatePeerEndpoint 切网均保留 subscribedUdpPort
        AudioMixer::AudioMixerEngine engine;
        AudioMixer::DistributedAudioMixerState st{};
        std::map<std::string, AudioMixer::AudioStreamSubscriptionPacket> subs;
        AudioMixer::AudioStreamSubscriptionPacket sub{};
        sub.subscriberHostId = "mac-peer";
        sub.wantSystemAudio = true;
        sub.wantActiveMic = false;
        sub.targetUdpPort = 49535u;
        subs["mac-peer"] = sub;
        engine.ApplyDesiredRouting(st, {}, subs, true, true);

        std::array<uint8_t, AudioMixer::kSessionKeyBytes> key{};
        key.fill(0x5Au);
        engine.ConfigurePeerSession("mac-peer", 0x12345678u, "192.168.3.64", 49530u, key);
        auto target1 = engine.GetPeerSessionTarget("mac-peer");
        EXPECT_TRUE(target1.has_value());
        EXPECT_EQ(target1->peerIp, "192.168.3.64");
        EXPECT_EQ(target1->peerUdpPort, 49530u);
        EXPECT_EQ(target1->subscribedUdpPort, 49535u);

        // 无缝切到有线 IPv6 Link-Local：仅更新 peerIp，保留已订阅端口 49535
        engine.UpdatePeerEndpoint("mac-peer", "fe80::cd7:3884:9aec:e673%12");
        auto target2 = engine.GetPeerSessionTarget("mac-peer");
        EXPECT_TRUE(target2.has_value());
        EXPECT_EQ(target2->peerIp, "fe80::cd7:3884:9aec:e673%12");
        EXPECT_EQ(target2->subscribedUdpPort, 49535u);
    }

    // 22. RC-2 + v2.0 4 组合零回声真值表（{Local} / {Remote} / {Local,Remote} / {} × 静音/Loopback/AEC）
    void TestWindowsDefaultOutputRoutingAndSilenceTruthTable()
    {
        auto eval = [](
            bool bypass,
            bool defRoutedLocal,
            bool defHasActiveRemote,
            bool otherNeedLoopback,
            bool remoteSub,
            bool localMuted,
            bool wantAec = false,
            bool defLoudspeaker = true) {
            return AudioMixer::ComputeWindowsDefaultOutputPolicy(
                bypass, defRoutedLocal, defHasActiveRemote, otherNeedLoopback, remoteSub, localMuted, wantAec, defLoudspeaker);
        };

        // 组合 1: {Local}，bypass=true，无其他消费者 -> 全关零开销
        {
            auto d = eval(true, true, false, false, false, false);
            EXPECT_TRUE(!d.defaultSlotUsesLocalLoopback);
            EXPECT_TRUE(!d.needDefaultRenderSlot);
            EXPECT_TRUE(!d.needLocalAecRefFromDefault);
            EXPECT_TRUE(!d.needLoopback);
            EXPECT_TRUE(!d.shouldSilenceDefault);
            EXPECT_TRUE(!d.armLoopbackProbe);
            EXPECT_TRUE(!d.shouldSuppressNonSelfDefaultSessions);

            // bypass=true 即使传了 defHasActiveRemote=true 也严禁抑制
            auto dBypassRemote = eval(true, false, true, false, false, false);
            EXPECT_TRUE(!dBypassRemote.shouldSuppressNonSelfDefaultSessions);
        }
        // 组合 1b: {Local}，托管态（如 localVol < 100%），无远端订阅、无其他输出 -> 零回声不建默认槽
        {
            auto d = eval(false, true, false, false, false, false);
            EXPECT_TRUE(!d.defaultSlotUsesLocalLoopback);
            EXPECT_TRUE(!d.needDefaultRenderSlot);
            EXPECT_TRUE(!d.needLoopback);
            EXPECT_TRUE(!d.shouldSilenceDefault);
            EXPECT_TRUE(!d.armLoopbackProbe);
            EXPECT_TRUE(!d.shouldSuppressNonSelfDefaultSessions);
        }
        // 组合 1c: {Local} + localHostMuted=true -> 权威静音默认输出且不启 Loopback，不启用会话级抑制
        {
            auto d = eval(false, true, false, false, false, true);
            EXPECT_TRUE(!d.needDefaultRenderSlot);
            EXPECT_TRUE(!d.needLocalAecRefFromDefault);
            EXPECT_TRUE(!d.needLoopback);
            EXPECT_TRUE(d.shouldSilenceDefault);
            EXPECT_TRUE(!d.armLoopbackProbe);
            EXPECT_TRUE(!d.shouldSuppressNonSelfDefaultSessions);
        }
        // 组合 1d: {Local} + remoteSub=1 -> Loopback 推 UDP，不建默认槽
        {
            auto d = eval(false, true, false, false, true, false);
            EXPECT_TRUE(!d.needDefaultRenderSlot);
            EXPECT_TRUE(d.needLoopback);
            EXPECT_TRUE(!d.shouldSilenceDefault);
            EXPECT_TRUE(!d.armLoopbackProbe);
            EXPECT_TRUE(!d.shouldSuppressNonSelfDefaultSessions);
        }
        // 组合 1e: {Local} + otherLocalOutputsNeedLoopback=1 -> 默认 0ms 直出，Loopback 喂给其他非默认输出
        {
            auto d = eval(false, true, false, true, false, false);
            EXPECT_TRUE(!d.needDefaultRenderSlot);
            EXPECT_TRUE(d.needLoopback);
            EXPECT_TRUE(!d.shouldSilenceDefault);
            EXPECT_TRUE(!d.shouldSuppressNonSelfDefaultSessions);
        }
        // 组合 1f: {Local} + wantAec=1 + 外放扬声器 -> 开启 Loopback 镜像喂 AEC3 参考
        {
            auto dAec = eval(false, true, false, false, false, false, true, true);
            EXPECT_TRUE(dAec.needLocalAecRefFromDefault);
            EXPECT_TRUE(dAec.needLoopback);
            EXPECT_TRUE(!dAec.needDefaultRenderSlot);
            EXPECT_TRUE(!dAec.shouldSilenceDefault);
            EXPECT_TRUE(!dAec.shouldSuppressNonSelfDefaultSessions);

            // 若默认设备是耳机，则不需要 AEC 参考与 Loopback
            auto dHp = eval(false, true, false, false, false, false, true, false);
            EXPECT_TRUE(!dHp.needLocalAecRefFromDefault);
            EXPECT_TRUE(!dHp.needLoopback);
            EXPECT_TRUE(!dHp.shouldSuppressNonSelfDefaultSessions);
        }
        // 组合 2: {Remote}（仅接入远端主机，未接入本机）-> 建默认槽播远端、永久禁用 sources[0]、不静音默认硬件；
        // 当 !needLoopback 时必须启用非本进程会话抑制，彻底消除本机串音！
        {
            auto d = eval(false, false, true, false, false, false, true, true);
            EXPECT_TRUE(!d.defaultSlotUsesLocalLoopback);
            EXPECT_TRUE(d.needDefaultRenderSlot);
            EXPECT_TRUE(!d.needLocalAecRefFromDefault);
            EXPECT_TRUE(!d.needLoopback);
            EXPECT_TRUE(!d.shouldSilenceDefault);
            EXPECT_TRUE(!d.armLoopbackProbe);
            EXPECT_TRUE(d.shouldSuppressNonSelfDefaultSessions);

            // 若此时其他本地输出也需要本机 Loopback（交叉路由），needLoopback=true -> 严禁静音非本进程会话，否则切断本机 Loopback！
            auto dWithOther = eval(false, false, true, true, false, false);
            EXPECT_TRUE(!dWithOther.defaultSlotUsesLocalLoopback);
            EXPECT_TRUE(dWithOther.needDefaultRenderSlot);
            EXPECT_TRUE(dWithOther.needLoopback);
            EXPECT_TRUE(!dWithOther.shouldSilenceDefault);
            EXPECT_TRUE(!dWithOther.shouldSuppressNonSelfDefaultSessions);

            // 若远端订阅了本机系统音（交叉路由），needLoopback=true -> 同样必为 false
            auto dWithRemoteSub = eval(false, false, true, false, true, false);
            EXPECT_TRUE(dWithRemoteSub.needLoopback);
            EXPECT_TRUE(!dWithRemoteSub.shouldSuppressNonSelfDefaultSessions);

            // 但若本机音源也静音/0%（localMuted=true），则 needLoopback=false -> 即使有交叉订阅也安全启用会话抑制
            auto dWithRemoteSubLocalMuted = eval(false, false, true, false, true, true);
            EXPECT_TRUE(!dWithRemoteSubLocalMuted.needLoopback);
            EXPECT_TRUE(dWithRemoteSubLocalMuted.shouldSuppressNonSelfDefaultSessions);
        }
        // 组合 3: {Local, Remote}（同时接入本机与远端）-> 本机 0ms 原生直出 + 默认槽仅混远端（sources[0]=false）
        {
            auto d = eval(false, true, true, false, false, false);
            EXPECT_TRUE(!d.defaultSlotUsesLocalLoopback);
            EXPECT_TRUE(d.needDefaultRenderSlot);
            EXPECT_TRUE(!d.needLocalAecRefFromDefault);
            EXPECT_TRUE(!d.needLoopback);
            EXPECT_TRUE(!d.shouldSilenceDefault);
            EXPECT_TRUE(!d.shouldSuppressNonSelfDefaultSessions);

            // {Local, Remote} + localMuted=true（或本机音量拉到 0%）-> 不建 Loopback 且必启用非本进程会话抑制！
            auto dLocalMuted = eval(false, true, true, false, false, true);
            EXPECT_TRUE(dLocalMuted.needDefaultRenderSlot);
            EXPECT_TRUE(!dLocalMuted.needLoopback);
            EXPECT_TRUE(!dLocalMuted.shouldSilenceDefault);
            EXPECT_TRUE(dLocalMuted.shouldSuppressNonSelfDefaultSessions);

            // {Local, Remote} + wantAec + 外放扬声器 -> 需 Loopback 辅助 AEC 参考，默认槽仍保持 sources[0]=false，不抑制会话
            auto dAec = eval(false, true, true, false, false, false, true, true);
            EXPECT_TRUE(!dAec.defaultSlotUsesLocalLoopback);
            EXPECT_TRUE(dAec.needDefaultRenderSlot);
            EXPECT_TRUE(!dAec.needLocalAecRefFromDefault);
            EXPECT_TRUE(dAec.needLoopback);
            EXPECT_TRUE(!dAec.shouldSilenceDefault);
            EXPECT_TRUE(!dAec.shouldSuppressNonSelfDefaultSessions);
        }
        // 组合 4: {} 或默认输出已静音（无本机也无远端）-> 无论 bypass=true/false 必权威静音默认输出，且无需会话级抑制
        {
            auto dBypass = eval(true, false, false, false, false, false);
            EXPECT_TRUE(!dBypass.needDefaultRenderSlot);
            EXPECT_TRUE(!dBypass.needLoopback);
            EXPECT_TRUE(dBypass.shouldSilenceDefault);
            EXPECT_TRUE(!dBypass.armLoopbackProbe);
            EXPECT_TRUE(!dBypass.shouldSuppressNonSelfDefaultSessions);

            auto dManaged = eval(false, false, false, false, false, false);
            EXPECT_TRUE(!dManaged.needDefaultRenderSlot);
            EXPECT_TRUE(!dManaged.needLoopback);
            EXPECT_TRUE(dManaged.shouldSilenceDefault);
            EXPECT_TRUE(!dManaged.armLoopbackProbe);
            EXPECT_TRUE(!dManaged.shouldSuppressNonSelfDefaultSessions);

            // {} 但其他本地输出需要本机 Loopback -> 静音默认 + 启动 60ms 探针
            auto dOther = eval(false, false, false, true, false, false);
            EXPECT_TRUE(!dOther.needDefaultRenderSlot);
            EXPECT_TRUE(dOther.needLoopback);
            EXPECT_TRUE(dOther.shouldSilenceDefault);
            EXPECT_TRUE(dOther.armLoopbackProbe);
            EXPECT_TRUE(!dOther.shouldSuppressNonSelfDefaultSessions);

            // {} 但远端订阅本机系统音 -> 静音默认 + 启动 60ms 探针
            auto dRemoteSub = eval(false, false, false, false, true, false);
            EXPECT_TRUE(!dRemoteSub.needDefaultRenderSlot);
            EXPECT_TRUE(dRemoteSub.needLoopback);
            EXPECT_TRUE(dRemoteSub.shouldSilenceDefault);
            EXPECT_TRUE(dRemoteSub.armLoopbackProbe);
            EXPECT_TRUE(!dRemoteSub.shouldSuppressNonSelfDefaultSessions);
        }
    }

    // 23. RC-3：外接显示器绑定严格拒绝非本机物理直连的未插线屏
    void TestBindDisplaySpeakersRejectsOffHostUnplugged()
    {
        // 场景 A：两台同型号 Redmi 27U 均 BLE 在线，[1] 竖屏接在对端（hasPhysicalDisplay=false），[2] 横屏接在本机（true）
        std::vector<AudioMixer::AudioEndpointDescriptor> outputs;
        AudioMixer::AudioEndpointDescriptor hdmi{};
        hdmi.globalId = "win::hdmi-1";
        hdmi.hostId = "win";
        hdmi.platformUid = "hdmi-1";
        hdmi.displayName = "Mi Monitor (NVIDIA High Definition Audio)";
        hdmi.isInput = false;
        hdmi.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
        hdmi.gainMode = AudioMixer::OutputGainControlMode::OsEndpointHardware;
        outputs.push_back(hdmi);

        std::vector<AudioMixer::OnlineDisplaySpeakerTarget> displays = {
            AudioMixer::OnlineDisplaySpeakerTarget{ "mon-1", "竖屏", true, false, false, {}, {}, {}, false },
            AudioMixer::OnlineDisplaySpeakerTarget{ "mon-2", "横屏", true, false, true, {}, {}, {}, false },
        };
        EXPECT_EQ(AudioMixer::BindDisplaySpeakersInPlace(outputs, displays), 1u);
        EXPECT_TRUE(outputs[0].linkedDisplayKey.has_value());
        EXPECT_EQ(*outputs[0].linkedDisplayKey, "mon-2");
        EXPECT_EQ(outputs[0].displayName, "横屏");
        EXPECT_EQ(outputs[0].gainMode, AudioMixer::OutputGainControlMode::SmartMonitorBleAdb);

        // 场景 B：全部目标均为 hasPhysicalDisplay=false -> 返回 0，绝不误绑他机显示器
        std::vector<AudioMixer::AudioEndpointDescriptor> outputs2 = { hdmi };
        std::vector<AudioMixer::OnlineDisplaySpeakerTarget> allUnplugged = {
            AudioMixer::OnlineDisplaySpeakerTarget{ "mon-1", "竖屏", true, false, false, {}, {}, {}, false },
            AudioMixer::OnlineDisplaySpeakerTarget{ "mon-2", "横屏", true, false, false, {}, {}, {}, false },
        };
        EXPECT_EQ(AudioMixer::BindDisplaySpeakersInPlace(outputs2, allUnplugged), 0u);
        EXPECT_TRUE(!outputs2[0].linkedDisplayKey.has_value());
        EXPECT_EQ(outputs2[0].gainMode, AudioMixer::OutputGainControlMode::OsEndpointHardware);
    }

    // 24. P2 + H11：活跃门控 ASRC 欠载按块计数与未 primed/DTX 零欠载
    void TestActiveGatedAsrcUnderrunAndBlockCounting()
    {
        AudioMixer::SpscAudioRingBuffer ring(4096u, 2u, 48000.0);
        AudioMixer::PiAsrcResampler asrc(2u, 48000.0, 15.0);
        std::vector<float> out(480u * 2u, 1.0f);

        // 未 primed 空环拉取 1000 次：UnderrunCount 必须为 0、保持未 primed、ratio == 1.0、输出纯静音
        for (int i = 0; i < 1000; ++i)
        {
            asrc.ProcessFromRing(ring, out.data(), 480u, true);
        }
        EXPECT_EQ(asrc.UnderrunCount(), 0u);
        EXPECT_TRUE(!asrc.IsPrimed());
        EXPECT_NEAR(asrc.CurrentRatio(), 1.0, 1e-12);
        EXPECT_NEAR(out[0], 0.0f, 1e-6);
        EXPECT_NEAR(out.back(), 0.0f, 1e-6);

        // 喂入 480 帧有效音频并完整消费 1 块：完成 primed 且零欠载
        std::vector<float> in(480u * 2u, 0.25f);
        EXPECT_EQ(ring.WriteFrames(in.data(), 480u), 480u);
        asrc.ProcessFromRing(ring, out.data(), 480u, true);
        EXPECT_TRUE(asrc.IsPrimed());
        EXPECT_EQ(asrc.UnderrunCount(), 0u);

        // 消费完后继续从空环拉取 3 个 480 帧块（updatePiControl=true）：精确计 3 次而非 1440 次
        for (int i = 0; i < 3; ++i)
        {
            asrc.ProcessFromRing(ring, out.data(), 480u, true);
        }
        EXPECT_EQ(asrc.UnderrunCount(), 3u);

        // DTX 休眠期（updatePiControl=false）继续拉取 10 块：不递增欠载计数
        for (int i = 0; i < 10; ++i)
        {
            asrc.ProcessFromRing(ring, out.data(), 480u, false);
        }
        EXPECT_EQ(asrc.UnderrunCount(), 3u);
    }

    // 25. RC-4 / M5-1.2：严禁对物理麦克风写 OS 级硬件静音（恒返 false）+ 粗量化校验 + 防双重衰减软件增益
    void TestMicHardwareMutePolicyAndAntiDoubleAttenuation()
    {
        // M5-1.2：8 组真值全部恒返 false，物理麦克风闭麦一律走纯软件零帧门控
        EXPECT_TRUE(!AudioMixer::ComputeMicHardwareMutePolicy(true, true, true));
        EXPECT_TRUE(!AudioMixer::ComputeMicHardwareMutePolicy(true, true, false));
        EXPECT_TRUE(!AudioMixer::ComputeMicHardwareMutePolicy(true, false, true));
        EXPECT_TRUE(!AudioMixer::ComputeMicHardwareMutePolicy(true, false, false));
        EXPECT_TRUE(!AudioMixer::ComputeMicHardwareMutePolicy(false, true, true));
        EXPECT_TRUE(!AudioMixer::ComputeMicHardwareMutePolicy(false, true, false));
        EXPECT_TRUE(!AudioMixer::ComputeMicHardwareMutePolicy(false, false, true));
        EXPECT_TRUE(!AudioMixer::ComputeMicHardwareMutePolicy(false, false, false));

        // 粗量化蓝牙 HFP 步进校验（> 3.5 dB、<= 0、非法区间或查询失败均禁用硬件音量）
        EXPECT_TRUE(AudioMixer::IsMicHardwareVolumeRangeUsable(true, -30.0f, 0.0f, 1.0f));
        EXPECT_TRUE(AudioMixer::IsMicHardwareVolumeRangeUsable(true, -40.0f, 10.0f, 3.5f));
        EXPECT_TRUE(!AudioMixer::IsMicHardwareVolumeRangeUsable(true, -45.0f, 0.0f, 3.6f));
        EXPECT_TRUE(!AudioMixer::IsMicHardwareVolumeRangeUsable(true, -45.0f, 0.0f, 6.0f));
        EXPECT_TRUE(!AudioMixer::IsMicHardwareVolumeRangeUsable(true, 0.0f, 0.0f, 1.0f));
        EXPECT_TRUE(!AudioMixer::IsMicHardwareVolumeRangeUsable(true, -30.0f, 0.0f, 0.0f));
        EXPECT_TRUE(!AudioMixer::IsMicHardwareVolumeRangeUsable(false, -30.0f, 0.0f, 1.0f));

        // 防双重衰减：硬件输入音量生效时软件采集增益保持 1.0f（静音为 0.0f），硬件不可用时回退软件增益
        EXPECT_NEAR(AudioMixer::ComputeMicSoftwareCaptureGain(40, false, true), 1.0f, 1e-6);
        EXPECT_NEAR(AudioMixer::ComputeMicSoftwareCaptureGain(80, true, true), 0.0f, 1e-6);
        EXPECT_NEAR(AudioMixer::ComputeMicSoftwareCaptureGain(40, false, false), 0.4f, 1e-6);
        EXPECT_NEAR(AudioMixer::ComputeMicSoftwareCaptureGain(40, true, false), 0.0f, 1e-6);
    }

    // 26. W1 / M5-1.4：ResolveMicReceiveEnabled 缺失键默认 false + MergeRemoteState 无 stamp 首次同步兜底与严格 LWW
    void TestMicReceiveDefaultAndMergeFallbackLww()
    {
        std::map<std::string, bool> emptyMap;
        EXPECT_TRUE(!AudioMixer::ResolveMicReceiveEnabled(emptyMap, "win-host"));
        EXPECT_TRUE(!AudioMixer::ResolveMicReceiveEnabled(emptyMap, "mac-host"));

        std::map<std::string, bool> explicitMap{
            { "win-host", false },
            { "mac-host", true },
        };
        EXPECT_TRUE(!AudioMixer::ResolveMicReceiveEnabled(explicitMap, "win-host"));
        EXPECT_TRUE(AudioMixer::ResolveMicReceiveEnabled(explicitMap, "mac-host"));
        EXPECT_TRUE(!AudioMixer::ResolveMicReceiveEnabled(explicitMap, "other-host"));

        // 1) 远端携带 micReceivers 但缺失 micReceiverStamps：本地尚未包含该 hostId 时兜底接纳远端值
        AudioMixer::DistributedAudioMixerState local{};
        local.micReceivers["mac-host"] = true;
        local.micReceiverStamps["mac-host"] = { 3, "mac-host" };

        AudioMixer::DistributedAudioMixerState remoteNoStamp{};
        remoteNoStamp.micReceivers["win-host"] = false;
        remoteNoStamp.micReceivers["mac-host"] = false; // 缺失 stamp，绝不可覆盖本地已有值
        AudioMixer::StateReducer::MergeRemoteState(local, remoteNoStamp);
        EXPECT_TRUE(local.micReceivers.contains("win-host"));
        EXPECT_TRUE(!local.micReceivers["win-host"]);
        EXPECT_TRUE(local.micReceivers["mac-host"]); // 本地已有值受保护不被无 stamp 远端覆写

        // 2) 后续带 stamp 的更新到达：严格 LWW 接管
        AudioMixer::DistributedAudioMixerState remoteStamped{};
        remoteStamped.micReceivers["win-host"] = true;
        remoteStamped.micReceiverStamps["win-host"] = { 1, "win-host" };
        remoteStamped.micReceivers["mac-host"] = false;
        remoteStamped.micReceiverStamps["mac-host"] = { 2, "win-host" }; // seq 2 < local seq 3 -> 不可覆盖
        AudioMixer::StateReducer::MergeRemoteState(local, remoteStamped);
        EXPECT_TRUE(local.micReceivers["win-host"]);
        EXPECT_EQ(local.micReceiverStamps["win-host"].lamportSeq, 1u);
        EXPECT_TRUE(local.micReceivers["mac-host"]);
        EXPECT_EQ(local.micReceiverStamps["mac-host"].lamportSeq, 3u);

        // 3) 更高 stamp（或同 seq 字典序更大 writerHostId）严格胜出
        AudioMixer::DistributedAudioMixerState remoteHigher{};
        remoteHigher.micReceivers["mac-host"] = false;
        remoteHigher.micReceiverStamps["mac-host"] = { 3, "win-host" }; // "win-host" > "mac-host"
        AudioMixer::StateReducer::MergeRemoteState(local, remoteHigher);
        EXPECT_TRUE(!local.micReceivers["mac-host"]);
        EXPECT_EQ(local.micReceiverStamps["mac-host"].writerHostId, "win-host");
    }

    // 27. 任务 2：物理连接归属固定分组与排序不变性（发声设备 + 麦克风均不随开关/音量/激活态跳动）
    void TestPhysicalHostGroupingAndStableSortInvariance()
    {
        auto makeDesc = [](
            std::string hostId,
            std::string hostShort,
            std::string uid,
            std::string name,
            bool isInput,
            AudioMixer::AudioEndpointKind kind) {
            AudioMixer::AudioEndpointDescriptor d{};
            d.globalId = AudioMixer::MakeDeviceGlobalId(hostId, uid);
            d.hostId = std::move(hostId);
            d.hostShortName = std::move(hostShort);
            d.platformUid = std::move(uid);
            d.displayName = std::move(name);
            d.isInput = isInput;
            d.kind = kind;
            d.isOnline = true;
            return d;
        };

        std::string const localHost = "win-local";
        std::vector<AudioMixer::AudioEndpointDescriptor> outputs = {
            makeDesc("peer-z", "ZetaMac", "spk-1", "Built-in", false, AudioMixer::AudioEndpointKind::BuiltInSpeaker),
            makeDesc("peer-a", "alphaMac", "ext-1", "USB DAC", false, AudioMixer::AudioEndpointKind::ExternalSpeaker),
            makeDesc("peer-a", "alphaMac", "disp-1", "Redmi 27U", false, AudioMixer::AudioEndpointKind::DisplaySpeaker),
            makeDesc("peer-a", "alphaMac", "hp-1", "AirPods Pro", false, AudioMixer::AudioEndpointKind::Headphones),
            makeDesc("peer-a", "alphaMac", "spk-1", "MacBook Pro Speakers", false, AudioMixer::AudioEndpointKind::BuiltInSpeaker),
            makeDesc(localHost, "Windows", "ext-1", "Edifier USB", false, AudioMixer::AudioEndpointKind::ExternalSpeaker),
            makeDesc(localHost, "Windows", "disp-b", "Beta Monitor", false, AudioMixer::AudioEndpointKind::DisplaySpeaker),
            makeDesc(localHost, "Windows", "disp-a", "alpha Monitor", false, AudioMixer::AudioEndpointKind::DisplaySpeaker),
            makeDesc(localHost, "Windows", "hp-2", "Sony WH", false, AudioMixer::AudioEndpointKind::Headphones),
            makeDesc(localHost, "Windows", "hp-1", "airpods", false, AudioMixer::AudioEndpointKind::Headphones),
            makeDesc(localHost, "Windows", "spk-1", "Realtek Speaker", false, AudioMixer::AudioEndpointKind::BuiltInSpeaker),
        };

        AudioMixer::SortEndpointsByPhysicalHostStable(outputs, localHost);

        std::vector<std::string> const expectedOutOrder = {
            "win-local::spk-1",  // 本机 BuiltInSpeaker (0)
            "win-local::hp-1",   // 本机 Headphones (1) - "airpods" < "Sony WH" (ASCII 忽略大小写)
            "win-local::hp-2",   // 本机 Headphones (1)
            "win-local::disp-a", // 本机 DisplaySpeaker (2) - "alpha Monitor" < "Beta Monitor"
            "win-local::disp-b", // 本机 DisplaySpeaker (2)
            "win-local::ext-1",  // 本机 ExternalSpeaker (3)
            "peer-a::spk-1",     // 对端 alphaMac（"alphaMac" < "ZetaMac"）BuiltInSpeaker
            "peer-a::hp-1",      // 对端 alphaMac Headphones
            "peer-a::disp-1",    // 对端 alphaMac DisplaySpeaker
            "peer-a::ext-1",     // 对端 alphaMac ExternalSpeaker
            "peer-z::spk-1",     // 对端 ZetaMac BuiltInSpeaker
        };
        EXPECT_EQ(outputs.size(), expectedOutOrder.size());
        for (size_t i = 0; i < expectedOutOrder.size(); ++i)
        {
            EXPECT_EQ(outputs[i].globalId, expectedOutOrder[i]);
        }

        // 模拟业务状态翻转（muted/volume 变化、激活态切换、断连挂起）后再排序，顺序 100% 不变
        AudioMixer::DistributedAudioMixerState state{};
        state.outputDevices["peer-z::spk-1"] = { 100, 100, false, { 1, "win-local" } };
        state.outputDevices["win-local::spk-1"] = { 0, 50, true, { 2, "win-local" } };
        outputs[0].isSuspendedByDisconnect = true;
        std::vector<AudioMixer::AudioEndpointDescriptor> reversed = outputs;
        std::reverse(reversed.begin(), reversed.end());
        AudioMixer::SortEndpointsByPhysicalHostStable(reversed, localHost);
        for (size_t i = 0; i < expectedOutOrder.size(); ++i)
        {
            EXPECT_EQ(reversed[i].globalId, expectedOutOrder[i]);
        }

        // 麦克风分组与组内固定序（不按 kind 跳动，仅按 displayName 忽略大小写 -> platformUid）
        std::vector<AudioMixer::AudioEndpointDescriptor> mics = {
            makeDesc("peer-a", "MacBook", "m2", "MacBook Pro Mic", true, AudioMixer::AudioEndpointKind::BuiltInMic),
            makeDesc("peer-a", "MacBook", "m1", "airpods mic", true, AudioMixer::AudioEndpointKind::HeadsetMic),
            makeDesc(localHost, "Windows", "uid-b", "Same Name", true, AudioMixer::AudioEndpointKind::ExternalMic),
            makeDesc(localHost, "Windows", "uid-a", "same name", true, AudioMixer::AudioEndpointKind::BuiltInMic),
            makeDesc(localHost, "Windows", "uid-c", "Blue Yeti", true, AudioMixer::AudioEndpointKind::ExternalMic),
        };
        AudioMixer::SortEndpointsByPhysicalHostStable(mics, localHost);
        std::vector<std::string> const expectedMicOrder = {
            "win-local::uid-c", // 本机 "Blue Yeti"
            "win-local::uid-a", // 本机 "same name" + uid-a < uid-b
            "win-local::uid-b", // 本机 "Same Name" + uid-b
            "peer-a::m1",       // 对端 "airpods mic"
            "peer-a::m2",       // 对端 "MacBook Pro Mic"
        };
        EXPECT_EQ(mics.size(), expectedMicOrder.size());
        for (size_t i = 0; i < expectedMicOrder.size(); ++i)
        {
            EXPECT_EQ(mics[i].globalId, expectedMicOrder[i]);
        }

        // 更换 activeMicGlobalId 后顺序 100% 不变
        AudioMixer::StateReducer::SelectActiveMic(state, "peer-a::m2", { 3, localHost });
        std::vector<AudioMixer::AudioEndpointDescriptor> micsAgain = mics;
        std::reverse(micsAgain.begin(), micsAgain.end());
        AudioMixer::SortEndpointsByPhysicalHostStable(micsAgain, localHost);
        for (size_t i = 0; i < expectedMicOrder.size(); ++i)
        {
            EXPECT_EQ(micsAgain[i].globalId, expectedMicOrder[i]);
        }
    }

    // 28. W3：30s 遥测追加 micTx / micRx / vmicNonZero 且直通期仅传麦也触发遥测
    void TestTelemetryIncludesMicAndVirtualMicCounters()
    {
        AudioMixer::AudioTelemetryHeartbeatFormatter formatter;
        AudioMixer::AudioTelemetrySnapshot bypassMicOnly{};
        bypassMicOnly.isDirectBypass = true;
        bypassMicOnly.activeRenderSlots = 0u;
        bypassMicOnly.txMicPackets = 12u;
        bypassMicOnly.rxMicPackets = 34u;
        bypassMicOnly.virtualMicNonZeroFrames = 4800u;

        auto const line = formatter.FormatIfActive(bypassMicOnly);
        EXPECT_TRUE(line.has_value());
        EXPECT_TRUE(line->find("micTx=12") != std::string::npos);
        EXPECT_TRUE(line->find("micRx=34") != std::string::npos);
        EXPECT_TRUE(line->find("vmicNonZero=4800") != std::string::npos);

        // 无新增增量时立即恢复空闲零噪音
        EXPECT_TRUE(!formatter.FormatIfActive(bypassMicOnly).has_value());
    }

    // 29. Per-Output LWW 并发乱序收敛、规范化、Toggle/Set/DisconnectAll 与离线主机过滤
    void TestPerOutputRoutingLwwAndStateOperations()
    {
        // NormalizeRoutedHostIds：去空白、过滤空串、去重、ASCII 升序
        auto const norm = AudioMixer::StateReducer::NormalizeRoutedHostIds({
            " win ", "", "   ", "mac", "win", "\talpha\n", "mac"
        });
        EXPECT_EQ(norm, (std::vector<std::string>{ "alpha", "mac", "win" }));

        AudioMixer::DistributedAudioMixerState st{};
        auto r1 = AudioMixer::StateReducer::ToggleOutputHostRoute(st, "win::spk", " win ", { 1, "win" });
        EXPECT_EQ(r1, (std::vector<std::string>{ "win" }));
        EXPECT_EQ(st.outputRouteStamps["win::spk"], (AudioMixer::EntityVersionStamp{ 1, "win" }));

        auto r2 = AudioMixer::StateReducer::ToggleOutputHostRoute(st, "win::spk", "mac", { 2, "win" });
        EXPECT_EQ(r2, (std::vector<std::string>{ "mac", "win" }));

        // 再次 Toggle 移除 "win"
        auto r3 = AudioMixer::StateReducer::ToggleOutputHostRoute(st, "win::spk", "win", { 3, "win" });
        EXPECT_EQ(r3, (std::vector<std::string>{ "mac" }));

        // SetOutputHostRoute 幂等接通与断开
        auto r4 = AudioMixer::StateReducer::SetOutputHostRoute(st, "win::spk", "win", true, { 4, "win" });
        EXPECT_EQ(r4, (std::vector<std::string>{ "mac", "win" }));
        auto r5 = AudioMixer::StateReducer::SetOutputHostRoute(st, "win::spk", "mac", false, { 5, "win" });
        EXPECT_EQ(r5, (std::vector<std::string>{ "win" }));

        // ResolveEffectiveRoutedHosts：仅取在线交集，对端离线不破坏性删除持久化路由，上线后无感恢复
        AudioMixer::StateReducer::SetOutputHostRoute(st, "win::spk", "mac", true, { 6, "win" });
        EXPECT_EQ(
            AudioMixer::StateReducer::ResolveEffectiveRoutedHosts(st, "win::spk", { "win" }),
            (std::vector<std::string>{ "win" }));
        EXPECT_EQ(
            AudioMixer::StateReducer::ResolveEffectiveRoutedHosts(st, "win::spk", { "win", "mac" }),
            (std::vector<std::string>{ "mac", "win" }));
        EXPECT_EQ(st.outputRoutes["win::spk"], (std::vector<std::string>{ "mac", "win" }));

        // DisconnectAllOutputRoutes
        AudioMixer::StateReducer::DisconnectAllOutputRoutes(st, "win::spk", { 7, "win" });
        EXPECT_TRUE(st.outputRoutes["win::spk"].empty());
        EXPECT_EQ(st.outputRouteStamps["win::spk"].lamportSeq, 7u);

        // 并发乱序 Per-Output LWW 收敛：不同输出互不干扰，同输出同 seq 字典序大 writerHostId 胜出
        AudioMixer::DistributedAudioMixerState nodeMac{};
        AudioMixer::StateReducer::SetOutputHostRoute(nodeMac, "mac::hp", "mac", true, { 10, "mac" });
        AudioMixer::StateReducer::SetOutputHostRoute(nodeMac, "win::27u", "mac", true, { 10, "mac" });

        AudioMixer::DistributedAudioMixerState nodeWin{};
        AudioMixer::StateReducer::SetOutputHostRoute(nodeWin, "win::spk", "win", true, { 10, "win" });
        AudioMixer::StateReducer::SetOutputHostRoute(nodeWin, "win::27u", "win", true, { 10, "win" });

        auto m1 = nodeMac;
        AudioMixer::StateReducer::MergeRemoteState(m1, nodeWin);
        auto m2 = nodeWin;
        AudioMixer::StateReducer::MergeRemoteState(m2, nodeMac);
        EXPECT_EQ(m1, m2);
        EXPECT_EQ(m1.outputRoutes["mac::hp"], (std::vector<std::string>{ "mac" }));
        EXPECT_EQ(m1.outputRoutes["win::spk"], (std::vector<std::string>{ "win" }));
        EXPECT_EQ(m1.outputRoutes["win::27u"], (std::vector<std::string>{ "win" }));
        EXPECT_EQ(m1.outputRouteStamps["win::27u"].writerHostId, "win");

        // 0x43 ApplyMutation("outputRoute") 乱序：旧 seq 必须被拒绝，空列表 [] 可清空路由
        AudioMixer::AudioTileMutationPacket staleMut{};
        staleMut.entityKind = "outputRoute";
        staleMut.entityId = "win::27u";
        staleMut.routedHostIds = std::vector<std::string>{ "mac" };
        staleMut.lamportSeq = 9;
        staleMut.writerHostId = "zz-host";
        EXPECT_TRUE(!AudioMixer::StateReducer::ApplyMutation(m1, staleMut));
        EXPECT_EQ(m1.outputRoutes["win::27u"], (std::vector<std::string>{ "win" }));

        AudioMixer::AudioTileMutationPacket clearMut{};
        clearMut.entityKind = "outputRoute";
        clearMut.entityId = "win::27u";
        clearMut.routedHostIds = std::vector<std::string>{};
        clearMut.muted = true;
        clearMut.enabled = false;
        clearMut.lamportSeq = 11;
        clearMut.writerHostId = "mac";
        auto clearParsed = AudioMixer::ParseAudioTileMutation(AudioMixer::SerializeAudioTileMutation(clearMut));
        EXPECT_TRUE(clearParsed.has_value());
        EXPECT_TRUE(clearParsed->routedHostIds.has_value());
        EXPECT_TRUE(clearParsed->routedHostIds->empty());
        EXPECT_TRUE(AudioMixer::StateReducer::ApplyMutation(m1, *clearParsed));
        EXPECT_TRUE(m1.outputRoutes["win::27u"].empty());
        EXPECT_EQ(m1.outputRouteStamps["win::27u"].lamportSeq, 11u);
    }

    // 30. 0x42 旧版无 outputRoutes 向后兼容合成路由 + 显式空 outputRoutes 不误合成
    void TestLegacyStateSyncCompatAndExplicitEmptyRoutes()
    {
        // 旧版 0x42 JSON：缺失 "outputRoutes" 与 "outputRouteStamps"
        std::string const legacyJson =
            R"({"stateEpoch":4,"writerHostId":"mac","activeMicId":null,)"
            R"("activeMicSelectionStamp":{"lamportSeq":0,"writerHostId":""},)"
            R"("micMuted":false,"micVolume":70,"micStates":{},"micReceiverHostIds":[],)"
            R"("micReceivers":{},"micReceiverStamps":{},)"
            R"("hostStates":{"mac":{"volume":100,"preMuteVolume":100,"muted":false,"stamp":{"lamportSeq":2,"writerHostId":"mac"}},)"
            R"("win":{"volume":80,"preMuteVolume":80,"muted":true,"stamp":{"lamportSeq":2,"writerHostId":"mac"}}},)"
            R"("outputStates":{"mac::spk":{"volume":60,"preMuteVolume":60,"muted":false,"stamp":{"lamportSeq":5,"writerHostId":"mac"}},)"
            R"("mac::hp":{"volume":40,"preMuteVolume":40,"muted":true,"stamp":{"lamportSeq":5,"writerHostId":"mac"}}}})";

        auto legacyPkt = AudioMixer::ParseAudioMixerStateSync(legacyJson);
        EXPECT_TRUE(legacyPkt.has_value());
        EXPECT_TRUE(!legacyPkt->hasExplicitOutputRoutes);

        AudioMixer::DistributedAudioMixerState local{};
        // 预先写入一条更高版本的本地路由：旧版兼容合成绝不可覆写更高戳
        local.outputRoutes["mac::hp"] = { "win" };
        local.outputRouteStamps["mac::hp"] = { 9, "win" };

        AudioMixer::StateReducer::MergeFullState(local, *legacyPkt);
        // 未静音输出合成所有未静音主机（仅 "mac"），随后 hostSources 自动归一化为非静音
        EXPECT_EQ(local.outputRoutes["mac::spk"], (std::vector<std::string>{ "mac" }));
        EXPECT_EQ(local.outputRouteStamps["mac::spk"], (AudioMixer::EntityVersionStamp{ 5, "mac" }));
        EXPECT_TRUE(!local.hostSources["win"].muted);
        EXPECT_EQ(local.hostSources["win"].volume, 80);
        EXPECT_TRUE(!local.hostSources["mac"].muted);
        // 本地更高版本路由受 LWW 保护不被旧版覆盖
        EXPECT_EQ(local.outputRoutes["mac::hp"], (std::vector<std::string>{ "win" }));
        EXPECT_EQ(local.outputRouteStamps["mac::hp"].lamportSeq, 9u);

        // 所有主机均静音时，旧版未静音输出回退到 [writerHostId]，随后全部主机归一化为非静音
        auto allMutedLegacy = *legacyPkt;
        allMutedLegacy.hostStates["mac"].muted = true;
        AudioMixer::DistributedAudioMixerState fresh{};
        AudioMixer::StateReducer::MergeFullState(fresh, allMutedLegacy);
        EXPECT_EQ(fresh.outputRoutes["mac::spk"], (std::vector<std::string>{ "mac" }));
        EXPECT_TRUE(fresh.outputRoutes["mac::hp"].empty());
        EXPECT_TRUE(!fresh.hostSources["mac"].muted);
        EXPECT_EQ(fresh.hostSources["mac"].volume, 100);
        EXPECT_TRUE(!fresh.hostSources["win"].muted);
        EXPECT_EQ(fresh.hostSources["win"].volume, 80);

        // 显式携带空 "outputRoutes":{} 的新版 0x42：hasExplicitOutputRoutes == true，绝不触发旧版合成
        std::string const v2EmptyRoutesJson =
            R"({"stateEpoch":6,"writerHostId":"mac","activeMicId":null,)"
            R"("activeMicSelectionStamp":{"lamportSeq":0,"writerHostId":""},)"
            R"("micMuted":false,"micVolume":70,"micStates":{},"micReceiverHostIds":[],)"
            R"("micReceivers":{},"micReceiverStamps":{},)"
            R"("hostStates":{"mac":{"volume":100,"preMuteVolume":100,"muted":false,"stamp":{"lamportSeq":6,"writerHostId":"mac"}}},)"
            R"("outputStates":{"mac::spk":{"volume":60,"preMuteVolume":60,"muted":false,"stamp":{"lamportSeq":6,"writerHostId":"mac"}}},)"
            R"("outputRoutes":{},"outputRouteStamps":{}})";
        auto v2Pkt = AudioMixer::ParseAudioMixerStateSync(v2EmptyRoutesJson);
        EXPECT_TRUE(v2Pkt.has_value());
        EXPECT_TRUE(v2Pkt->hasExplicitOutputRoutes);
        AudioMixer::DistributedAudioMixerState v2Local{};
        AudioMixer::StateReducer::MergeFullState(v2Local, *v2Pkt);
        EXPECT_TRUE(v2Local.outputRoutes.find("mac::spk") == v2Local.outputRoutes.end());
    }

    // 31. 新版 ShouldActivateAec3 路由门控 + 未连接设备音量键免疫
    void TestPerOutputAec3GatingAndUnroutedVolumeKeyImmunity()
    {
        AudioMixer::AudioEndpointDescriptor mic{};
        mic.globalId = "win::mic";
        mic.hostId = "win";
        mic.isInput = true;
        mic.kind = AudioMixer::AudioEndpointKind::ExternalMic;
        mic.isOnline = true;

        AudioMixer::AudioEndpointDescriptor spkRouted{};
        spkRouted.globalId = "win::spk";
        spkRouted.hostId = "win";
        spkRouted.isInput = false;
        spkRouted.kind = AudioMixer::AudioEndpointKind::BuiltInSpeaker;
        spkRouted.isOnline = true;

        AudioMixer::AudioEndpointDescriptor spkUnrouted{};
        spkUnrouted.globalId = "win::27u";
        spkUnrouted.hostId = "win";
        spkUnrouted.isInput = false;
        spkUnrouted.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
        spkUnrouted.isOnline = true;

        std::vector<AudioMixer::AudioEndpointDescriptor> const catalog = { mic, spkRouted, spkUnrouted };
        std::vector<std::string> const onlineHosts = { "mac", "win" };

        AudioMixer::DistributedAudioMixerState st{};
        st.activeMicGlobalId = "win::mic";
        st.micStates["win::mic"] = { 80, 80, false, { 1, "win" } };
        st.micReceivers["win"] = true;
        st.micReceivers["mac"] = false;
        st.hostSources["win"] = { 100, 100, false, { 1, "win" } };
        st.hostSources["mac"] = { 80, 80, false, { 1, "mac" } };
        st.outputDevices["win::spk"] = { 50, 50, false, { 1, "win" } };
        st.outputDevices["win::27u"] = { 60, 60, false, { 1, "win" } };

        // 1) 扬声器均未接入任何主机 -> AEC3 必须关闭
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldActivateAec3(st, catalog, onlineHosts, true));

        // 2) 接入了 "mac"，但 "mac" 主机处于静音 -> AEC3 仍关闭
        st.outputRoutes["win::spk"] = { "mac" };
        st.hostSources["mac"].muted = true;
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldActivateAec3(st, catalog, onlineHosts, true));

        // 3) "mac" 解除静音但音量为 0 -> AEC3 仍关闭
        st.hostSources["mac"].muted = false;
        st.hostSources["mac"].volume = 0;
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldActivateAec3(st, catalog, onlineHosts, true));

        // 4) "mac" 恢复音量 80% -> AEC3 立即激活
        st.hostSources["mac"].volume = 80;
        EXPECT_TRUE(AudioMixer::StateReducer::ShouldActivateAec3(st, catalog, onlineHosts, true));

        // 5) "mac" 离线（不在 onlineHosts 中）-> 有效路由为空 -> AEC3 关闭
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldActivateAec3(st, catalog, { "win" }, true));

        // 6) 所有在线主机均关闭收音（micReceivers 全 false）-> AEC3 关闭
        st.micReceivers["win"] = false;
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldActivateAec3(st, catalog, onlineHosts, true));
        st.micReceivers["win"] = true;

        // 7) 音量键免疫：win::spk 已路由 [mac]，win::27u 未路由 []
        int const steppedUp = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            st, catalog, onlineHosts, "up", 10, { 10, "win" });
        EXPECT_EQ(steppedUp, 1);
        EXPECT_EQ(st.outputDevices["win::spk"].volume, 60);
        EXPECT_EQ(st.outputDevices["win::27u"].volume, 60); // 未连接设备纹丝不动！

        int const mutedCnt = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            st, catalog, onlineHosts, "mute", 0, { 11, "win" });
        EXPECT_EQ(mutedCnt, 1);
        EXPECT_TRUE(st.outputDevices["win::spk"].muted);
        EXPECT_TRUE(!st.outputDevices["win::27u"].muted); // 未连接设备绝不被误静音！

        // 若随后断开 win::spk 的路由，再按静音键恢复时不会误恢复已断开设备
        st.outputRoutes["win::spk"].clear();
        int const restoredNone = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            st, catalog, onlineHosts, "mute", 0, { 12, "win" });
        EXPECT_EQ(restoredNone, 0);
        EXPECT_TRUE(st.outputDevices["win::spk"].muted);
    }

    // 32. 折叠态多输出等比主音量联动（零漂移 + 边界夹紧）与圆形旋钮极角解缠绕数学
    void TestProportionalMasterTargetsAndDialMath()
    {
        // 1. ComputeProportionalMasterTargets
        EXPECT_TRUE(AudioMixer::ComputeProportionalMasterTargets({}, 50).empty());
        EXPECT_EQ(AudioMixer::ComputeProportionalMasterTargets({ 30 }, 75), (std::vector<int>{ 75 }));
        EXPECT_EQ(AudioMixer::ComputeProportionalMasterTargets({ 20, 60 }, 50), (std::vector<int>{ 30, 70 }));

        // 基于起始快照 [20, 60]（均值 40）先后拖到上限 90（+50 -> [70, 100]）、下限 10（-30 -> [0, 30]）、再回 40 -> 精准还原 [20, 60] 零漂移
        std::vector<int> const startSnap = { 20, 60 };
        EXPECT_EQ(AudioMixer::ComputeProportionalMasterTargets(startSnap, 90), (std::vector<int>{ 70, 100 }));
        EXPECT_EQ(AudioMixer::ComputeProportionalMasterTargets(startSnap, 10), (std::vector<int>{ 0, 30 }));
        EXPECT_EQ(AudioMixer::ComputeProportionalMasterTargets(startSnap, 40), (std::vector<int>{ 20, 60 }));

        // 越界目标值自动夹紧至 [0, 100]
        EXPECT_EQ(AudioMixer::ComputeProportionalMasterTargets({ 10, 90 }, 150), (std::vector<int>{ 60, 100 }));
        EXPECT_EQ(AudioMixer::ComputeProportionalMasterTargets({ 10, 90 }, -20), (std::vector<int>{ 0, 40 }));

        // 2. UnwrapAngleDeltaDeg（顺时针增 / 逆时针减 / 跨 ±180° 死区无缝连续）
        EXPECT_NEAR(AudioMixer::UnwrapAngleDeltaDeg(20.0, 10.0), 10.0, 1e-9);
        EXPECT_NEAR(AudioMixer::UnwrapAngleDeltaDeg(10.0, 20.0), -10.0, 1e-9);
        // 顺时针跨过 +180° -> -180°：175° -> -175° 应为 +10°
        EXPECT_NEAR(AudioMixer::UnwrapAngleDeltaDeg(-175.0, 175.0), 10.0, 1e-9);
        // 逆时针跨过 -180° -> +180°：-175° -> +175° 应为 -10°
        EXPECT_NEAR(AudioMixer::UnwrapAngleDeltaDeg(175.0, -175.0), -10.0, 1e-9);
        // 非有限数保护
        EXPECT_NEAR(AudioMixer::UnwrapAngleDeltaDeg(std::nan(""), 10.0), 0.0, 1e-9);

        // 3. ComputeRotaryDialDeltaVolume（280° / 100 = 2.8° 每百分比 + 即时夹紧反转无死区）
        EXPECT_NEAR(AudioMixer::ComputeRotaryDialDeltaVolume(50.0, 2.8), 51.0, 1e-9);
        EXPECT_NEAR(AudioMixer::ComputeRotaryDialDeltaVolume(50.0, -28.0), 40.0, 1e-9);
        // 直接传入未解缠绕的跨 ±180° 差值（-350° -> +10°）
        EXPECT_NEAR(AudioMixer::ComputeRotaryDialDeltaVolume(50.0, -350.0), 50.0 + 10.0 / 2.8, 1e-9);
        EXPECT_NEAR(AudioMixer::ComputeRotaryDialDeltaVolume(50.0, 350.0), 50.0 - 10.0 / 2.8, 1e-9);

        // 顶到 100% 后继续顺时针仍保持 100.0，立即逆时针 -2.8° 立刻落到 99.0（零死区）
        double vHigh = AudioMixer::ComputeRotaryDialDeltaVolume(95.0, 56.0);
        EXPECT_NEAR(vHigh, 100.0, 1e-9);
        vHigh = AudioMixer::ComputeRotaryDialDeltaVolume(vHigh, 28.0);
        EXPECT_NEAR(vHigh, 100.0, 1e-9);
        vHigh = AudioMixer::ComputeRotaryDialDeltaVolume(vHigh, -2.8);
        EXPECT_NEAR(vHigh, 99.0, 1e-9);

        // 顶到 0% 后继续逆时针仍保持 0.0，立即顺时针 +2.8° 立刻升到 1.0（零死区）
        double vLow = AudioMixer::ComputeRotaryDialDeltaVolume(5.0, -56.0);
        EXPECT_NEAR(vLow, 0.0, 1e-9);
        vLow = AudioMixer::ComputeRotaryDialDeltaVolume(vLow, -28.0);
        EXPECT_NEAR(vLow, 0.0, 1e-9);
        vLow = AudioMixer::ComputeRotaryDialDeltaVolume(vLow, 2.8);
        EXPECT_NEAR(vLow, 1.0, 1e-9);
    }

    void TestOwnMiDisplaySessionIdentifierGuard()
    {
        // 1. 专用渲染 GUID 命中（大小写无关）
        EXPECT_TRUE(AudioMixer::IsOwnMiDisplaySessionIdentifier(
            L"{0.0.0.00000000}.{ep}|\\Device\\HarddiskVolume3\\App\\Custom.exe%b{9B3A1E44-7F2C-4E18-B862-6D4E5F9A21C0}"));
        // 2. 引擎进程 midisplayd.exe 与旧名 MiDisplay.exe 默认会话命中，严防误静音共享默认会话
        EXPECT_TRUE(AudioMixer::IsOwnMiDisplaySessionIdentifier(
            L"{0.0.0.00000000}.{ep}|\\Device\\HarddiskVolume3\\MiDisplay\\midisplayd.exe%b{00000000-0000-0000-0000-000000000000}|1%b12345"));
        EXPECT_TRUE(AudioMixer::IsOwnMiDisplaySessionIdentifier(
            L"{0.0.0.00000000}.{ep}|\\Device\\HarddiskVolume3\\MiDisplay\\MiDisplay.exe%b{00000000-0000-0000-0000-000000000000}|1%b12345"));
        // 3. 兼容旧名 MonitorSwitch.exe
        EXPECT_TRUE(AudioMixer::IsOwnMiDisplaySessionIdentifier(
            L"{0.0.0.00000000}.{ep}|\\Device\\HarddiskVolume3\\MonitorSwitch.exe%b{00000000-0000-0000-0000-000000000000}"));
        // 4. 第三方应用与系统提示音绝不误放行
        EXPECT_TRUE(!AudioMixer::IsOwnMiDisplaySessionIdentifier(
            L"{0.0.0.00000000}.{ep}|\\Device\\HarddiskVolume3\\Google\\Chrome\\chrome.exe%b{00000000-0000-0000-0000-000000000000}"));
        EXPECT_TRUE(!AudioMixer::IsOwnMiDisplaySessionIdentifier(
            L"{0.0.0.00000000}.{ep}|#%b{A9EF3FD9-4240-455E-A4D5-F2B3301887B2}"));
        // 5. 防止子串误判（如 FakeMiDisplay.exe）
        EXPECT_TRUE(!AudioMixer::IsOwnMiDisplaySessionIdentifier(
            L"{0.0.0.00000000}.{ep}|\\Device\\HarddiskVolume3\\FakeMiDisplay.exe%b{00000000-0000-0000-0000-000000000000}"));
        EXPECT_TRUE(!AudioMixer::IsOwnMiDisplaySessionIdentifier(L""));
    }

    // 34. RustAudioSyncBridge 后端枚举、环境变量覆盖、RT POD 上下文与 QPC 溢出安全换算
    void TestRustAudioSyncBridgeBackendAndRtContext()
    {
        EXPECT_EQ(static_cast<uint8_t>(AudioMixer::AudioEngineBackend::Legacy), 0u);
        EXPECT_EQ(static_cast<uint8_t>(AudioMixer::AudioEngineBackend::RustSyncV3), 1u);
        EXPECT_EQ(std::string(AudioMixer::AudioEngineBackendName(AudioMixer::AudioEngineBackend::Legacy)), "legacy");
        EXPECT_EQ(std::string(AudioMixer::AudioEngineBackendName(AudioMixer::AudioEngineBackend::RustSyncV3)), "rust_sync_v3");

        EXPECT_EQ(AudioMixer::ParseAudioEngineBackendValue("legacy"), AudioMixer::AudioEngineBackend::Legacy);
        EXPECT_EQ(AudioMixer::ParseAudioEngineBackendValue(" LEGACY \n"), AudioMixer::AudioEngineBackend::Legacy);
        EXPECT_EQ(AudioMixer::ParseAudioEngineBackendValue("v2"), AudioMixer::AudioEngineBackend::Legacy);
        EXPECT_EQ(AudioMixer::ParseAudioEngineBackendValue("0"), AudioMixer::AudioEngineBackend::Legacy);
        EXPECT_EQ(AudioMixer::ParseAudioEngineBackendValue("rust"), AudioMixer::AudioEngineBackend::RustSyncV3);
        EXPECT_EQ(AudioMixer::ParseAudioEngineBackendValue("RUST_SYNC_V3"), AudioMixer::AudioEngineBackend::RustSyncV3);
        EXPECT_EQ(AudioMixer::ParseAudioEngineBackendValue("v3"), AudioMixer::AudioEngineBackend::RustSyncV3);
        EXPECT_EQ(AudioMixer::ParseAudioEngineBackendValue("1"), AudioMixer::AudioEngineBackend::RustSyncV3);
        EXPECT_EQ(AudioMixer::ParseAudioEngineBackendValue("", AudioMixer::AudioEngineBackend::RustSyncV3),
            AudioMixer::AudioEngineBackend::RustSyncV3);
        EXPECT_EQ(AudioMixer::ParseAudioEngineBackendValue("unknown", AudioMixer::AudioEngineBackend::Legacy),
            AudioMixer::AudioEngineBackend::Legacy);

#ifndef _WIN32
        char const* prevEnv = std::getenv("MIDISPLAY_AUDIO_BACKEND");
        std::string const savedEnv = prevEnv ? std::string(prevEnv) : std::string{};
        bool const hadEnv = (prevEnv != nullptr);

        ::unsetenv("MIDISPLAY_AUDIO_BACKEND");
        EXPECT_EQ(AudioMixer::ResolveAudioEngineBackendFromEnv(), AudioMixer::AudioEngineBackend::RustSyncV3);
        ::setenv("MIDISPLAY_AUDIO_BACKEND", "legacy", 1);
        EXPECT_EQ(AudioMixer::ResolveAudioEngineBackendFromEnv(), AudioMixer::AudioEngineBackend::Legacy);
        ::setenv("MIDISPLAY_AUDIO_BACKEND", "rust", 1);
        EXPECT_EQ(AudioMixer::ResolveAudioEngineBackendFromEnv(), AudioMixer::AudioEngineBackend::RustSyncV3);

        if (hadEnv)
        {
            ::setenv("MIDISPLAY_AUDIO_BACKEND", savedEnv.c_str(), 1);
        }
        else
        {
            ::unsetenv("MIDISPLAY_AUDIO_BACKEND");
        }
#endif

        // RT 无锁上下文默认字段与原子延迟更新
        AudioMixer::RustRtCaptureContext capCtx{};
        EXPECT_TRUE(capCtx.ring == nullptr);
        EXPECT_EQ(capCtx.hwLatencyUs.load(), 0u);
        EXPECT_TRUE(capCtx.hwLatencyUs.is_lock_free());
        capCtx.hwLatencyUs.store(12500u, std::memory_order_relaxed);
        EXPECT_EQ(capCtx.hwLatencyUs.load(std::memory_order_relaxed), 12500u);

        AudioMixer::RustRtRenderContext renCtx{};
        EXPECT_TRUE(renCtx.ctx == nullptr);
        EXPECT_EQ(renCtx.endpointSlot, 0u);
        EXPECT_EQ(renCtx.hwLatencyUs.load(), 0u);
        EXPECT_TRUE(renCtx.hwLatencyUs.is_lock_free());
        renCtx.endpointSlot = 2u;
        renCtx.hwLatencyUs.store(14200u, std::memory_order_relaxed);
        EXPECT_EQ(renCtx.endpointSlot, 2u);
        EXPECT_EQ(renCtx.hwLatencyUs.load(std::memory_order_relaxed), 14200u);

        // QPC 溢出安全换算 + 单调时钟非递减
        EXPECT_EQ(AudioMixer::QpcTicksToMonoUs(10000000LL, 10000000LL), 1000000LL);
        EXPECT_EQ(AudioMixer::QpcTicksToMonoUs(1234567890123456LL, 10000000LL), 123456789012345LL);
        EXPECT_EQ(AudioMixer::QpcTicksToMonoUs(3579545LL, 3579545LL), 1000000LL);
        EXPECT_EQ(AudioMixer::QpcTicksToMonoUs(100LL, 0LL), 0LL);
        EXPECT_EQ(AudioMixer::QpcTicksToMonoUs(100LL, -1LL), 0LL);

        int64_t const t1 = AudioMixer::NowHostMonoUs();
        int64_t const t2 = AudioMixer::NowHostMonoUs();
        EXPECT_TRUE(t2 >= t1);
    }

    // 35. MDA1 Tag64 与 Rust core-rs md_crypto_compute_mda1_tag64 契约一致（hdr[0..24] || payload）
    void TestMda1Tag64InteroperabilityContract()
    {
        auto keyOpt = PeerProtocol::HexToFixedBytes<AudioMixer::kSessionKeyBytes>("00112233445566778899aabbccddeeff");
        EXPECT_TRUE(keyOpt.has_value());
        auto const& key = *keyOpt;

        AudioMixer::AudioUdpFrameHeader hdr{};
        hdr.version = 1u;
        hdr.isDtxHeartbeat = false;
        hdr.isEncrypted = false;
        hdr.channels = 2u;
        hdr.codec = AudioMixer::AudioCodecKind::Pcm16Le48k;
        hdr.streamKind = AudioMixer::AudioStreamKind::HostSystemAudio;
        hdr.frameSamples = 240u;
        hdr.sourceHostShortId = AudioMixer::DeriveHostShortId("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58");
        EXPECT_TRUE(hdr.sourceHostShortId != 0u);
        hdr.seq = 123u;
        hdr.captureMonotonicUs = 9876543210ULL;

        std::vector<float> pcm(240u * 2u, 0.35f);
        auto payload = AudioMixer::FloatToPcm16Le(pcm.data(), pcm.size());
        auto wire = AudioMixer::EncodeUdpFrame(hdr, payload.data(), payload.size(), key);
        EXPECT_EQ(wire.size(), AudioMixer::kUdpHeaderBytes + payload.size());

        // 验证线级 Tag64 严格等于 HMAC-SHA256(key, wire[0..24] || payload)[0..8]
        std::vector<uint8_t> macInput;
        macInput.reserve(24u + payload.size());
        macInput.insert(macInput.end(), wire.begin(), wire.begin() + 24);
        macInput.insert(macInput.end(), payload.begin(), payload.end());
        auto const digest = PeerProtocol::HmacSha256(key.data(), key.size(), macInput.data(), macInput.size());
        EXPECT_EQ(std::memcmp(wire.data() + 24, digest.data(), 8u), 0);

        // DTX 心跳帧（0 字节 payload）同理满足 HMAC-SHA256(key, wire[0..24])[0..8]
        hdr.isDtxHeartbeat = true;
        auto wireDtx = AudioMixer::EncodeUdpFrame(hdr, nullptr, 0u, key);
        EXPECT_EQ(wireDtx.size(), AudioMixer::kUdpHeaderBytes);
        auto const dtxDigest = PeerProtocol::HmacSha256(key.data(), key.size(), wireDtx.data(), 24u);
        EXPECT_EQ(std::memcmp(wireDtx.data() + 24, dtxDigest.data(), 8u), 0);

        // 直接通过 Rust Core FFI 校验 MDA1 Tag64 与 EncodeUdpFrame 逐字节一致
        std::array<uint8_t, 8> rustTag{};
        EXPECT_EQ(AudioMixer::RustAudioSyncBridge::ComputeLegacyMda1Tag64(
            key.data(), key.size(), wire.data(), payload.data(), payload.size(), rustTag.data()), MD_OK);
        EXPECT_EQ(std::memcmp(rustTag.data(), wire.data() + 24, 8u), 0);

        std::array<uint8_t, 8> rustDtxTag{};
        EXPECT_EQ(AudioMixer::RustAudioSyncBridge::ComputeLegacyMda1Tag64(
            key.data(), key.size(), wireDtx.data(), nullptr, 0u, rustDtxTag.data()), MD_OK);
        EXPECT_EQ(std::memcmp(rustDtxTag.data(), wireDtx.data() + 24, 8u), 0);
    }

    // 36. AudioMixerEngine 新增后端切换、声学偏移与 Chirp 标定公有接口闭环测试
    void TestAudioMixerEngineRustBackendAndCalibrationApi()
    {
        AudioMixer::AudioMixerEngine engine;
        EXPECT_EQ(engine.GetAudioEngineBackend(), AudioMixer::AudioEngineBackend::RustSyncV3);

        engine.SetAudioEngineBackend(AudioMixer::AudioEngineBackend::Legacy);
        EXPECT_EQ(engine.GetAudioEngineBackend(), AudioMixer::AudioEngineBackend::Legacy);

        engine.SetAudioEngineBackend(AudioMixer::AudioEngineBackend::RustSyncV3);
        EXPECT_EQ(engine.GetAudioEngineBackend(), AudioMixer::AudioEngineBackend::RustSyncV3);

        std::string const hostUuid = "8b2f1a24-6c5b-4b4e-9a3d-6e9d1c0b7a51";
        EXPECT_TRUE(engine.Start(hostUuid, "WinTest", AudioMixer::EngineCallbacks{}));
        EXPECT_TRUE(engine.IsRunning());

        // 用户声学偏移支持传 globalId 与 platformUid
        EXPECT_TRUE(engine.SetEndpointUserAcousticOffsetMs(hostUuid + "::spk-01", 12.5));
        EXPECT_TRUE(engine.SetEndpointUserAcousticOffsetMs("spk-01", -300.0)); // 自动夹紧至 [-250, 250]
        EXPECT_TRUE(!engine.SetEndpointUserAcousticOffsetMs("", 5.0));

        // 标定启动与轮询（启动前 -1，启动后 0 进行中，并立即退出 bypass）
        double delayMs = 0.0;
        float snrDb = 0.0f;
        EXPECT_EQ(engine.PollAcousticChirpCalibration(delayMs, snrDb), -1);
        EXPECT_EQ(engine.GetActiveMicLevelPermille(), 0u);
        EXPECT_TRUE(!engine.IsLevel3VirtualBusUnavailableHint());
        EXPECT_TRUE(!engine.HasVirtualMicSink());
        EXPECT_TRUE(engine.StartAcousticChirpCalibration(hostUuid + "::spk-01"));
        EXPECT_TRUE(!engine.IsDirectHardwareBypass());
        // Chirp 标定期间调用 ApplyDesiredRouting 仍保持退出 bypass，确保目标输出渲染线程持续运行
        AudioMixer::DistributedAudioMixerState emptyState{};
        engine.ApplyDesiredRouting(emptyState, {}, {}, true, true);
        EXPECT_TRUE(!engine.IsDirectHardwareBypass());
        EXPECT_EQ(engine.PollAcousticChirpCalibration(delayMs, snrDb), 0);

        // Legacy 模式下拒绝启动 Rust Chirp 标定
        engine.SetAudioEngineBackend(AudioMixer::AudioEngineBackend::Legacy);
        EXPECT_TRUE(!engine.StartAcousticChirpCalibration(hostUuid + "::spk-01"));

        engine.Stop();
        EXPECT_TRUE(!engine.IsRunning());
    }

    // 37. 0x40 AudioSessionHello 防丢失 1-RTT 回握、requestReply 编解码、自愈冷却与 HasPeerSession 闭环
    void TestMediaClockMapping()
    {
        using namespace AudioMixer;
        std::array<uint8_t, 40> frame{};
        for (int64_t delta : { 1234567890LL, -1234567890LL })
        {
            auto offset = MediaClockOffset("a", "z", "macos", true, delta);
            EXPECT_TRUE(offset.has_value() && *offset == delta);
            PeerProtocol::WriteBeInt64(frame.data() + 16, 5000000000LL);
            PeerProtocol::WriteBe32(frame.data() + 24, 30000);
            MapMediaTimestamp(frame.data(), offset, true);
            EXPECT_EQ(PeerProtocol::ReadBeInt64(frame.data() + 16), 5000000000LL + delta);
            MapMediaTimestamp(frame.data(), offset, false);
            EXPECT_EQ(PeerProtocol::ReadBeInt64(frame.data() + 16), 5000000000LL);
            EXPECT_EQ(PeerProtocol::ReadBe32(frame.data() + 24), 30000u);
        }
        EXPECT_EQ(MediaClockOffset("a", "z", "windows", true, 200).value(), 0);
        MapMediaTimestamp(frame.data(), MediaClockOffset("a", "z", "macos", false, 0), false, 700);
        EXPECT_EQ(PeerProtocol::ReadBeInt64(frame.data() + 16), 700);
        EXPECT_EQ(PeerProtocol::ReadBe32(frame.data() + 24), 0u);
    }

    void TestAudioSessionHelloAntiLossAndSelfHealPolicy()
    {
        // 1. JSON 编解码兼容：requestReply=false 不写冗余字段，requestReply=true 完整往返
        AudioMixer::AudioSessionHelloPacket plain{};
        plain.hostId = "win-uuid";
        plain.hostShortId = 0xB2810686u;
        plain.udpMediaPort = 49530u;
        plain.sessionKeyHex = "00112233445566778899aabbccddeeff";
        plain.capabilities = { "pcm16_5ms", "dtx", "aec3" };
        plain.osVersion = "Windows";
        plain.requestReply = false;
        std::string const plainJson = AudioMixer::SerializeAudioSessionHello(plain);
        EXPECT_TRUE(plainJson.find("requestReply") == std::string::npos);
        auto parsedPlain = AudioMixer::ParseAudioSessionHello(plainJson);
        EXPECT_TRUE(parsedPlain.has_value());
        EXPECT_TRUE(!parsedPlain->requestReply);

        AudioMixer::AudioSessionHelloPacket req = plain;
        req.requestReply = true;
        std::string const reqJson = AudioMixer::SerializeAudioSessionHello(req);
        EXPECT_TRUE(reqJson.find("\"requestReply\":true") != std::string::npos);
        auto parsedReq = AudioMixer::ParseAudioSessionHello(reqJson);
        EXPECT_TRUE(parsedReq.has_value());
        EXPECT_TRUE(parsedReq->requestReply);

        // 2. 1-RTT 回握与零死循环收敛
        AudioMixer::PeerAudioHelloFingerprint fp1{ "11111111111111111111111111111111", 49530u, 0x8C4C77CDu };
        AudioMixer::PeerAudioHelloFingerprint fp2{ "22222222222222222222222222222222", 49530u, 0x8C4C77CDu };
        EXPECT_TRUE(AudioMixer::ShouldReplyToAudioSessionHello(std::nullopt, fp1, false));
        EXPECT_TRUE(!AudioMixer::ShouldReplyToAudioSessionHello(fp1, fp1, false));
        EXPECT_TRUE(AudioMixer::ShouldReplyToAudioSessionHello(fp1, fp2, false));
        EXPECT_TRUE(AudioMixer::ShouldReplyToAudioSessionHello(fp1, fp1, true));

        // 3. 自愈 3000ms 冷却校验
        EXPECT_TRUE(AudioMixer::ShouldSendSelfHealAudioHello(10000u, 0u));
        EXPECT_TRUE(!AudioMixer::ShouldSendSelfHealAudioHello(12999u, 10000u));
        EXPECT_TRUE(AudioMixer::ShouldSendSelfHealAudioHello(13000u, 10000u));

        // 4. AudioMixerEngine::HasPeerSession 生命周期校验
        AudioMixer::AudioMixerEngine engine;
        EXPECT_TRUE(!engine.HasPeerSession("mac-peer"));
        std::array<uint8_t, AudioMixer::kSessionKeyBytes> key{};
        key.fill(0x3Cu);
        engine.ConfigurePeerSession("mac-peer", 0x8C4C77CDu, "fe80::1%12", 49530u, key);
        EXPECT_TRUE(engine.HasPeerSession("mac-peer"));
        engine.RemovePeerSession("mac-peer");
        EXPECT_TRUE(!engine.HasPeerSession("mac-peer"));
    }

    // 38. Fix 4: 0x45 远端系统音频订阅空载防误触（VB-Cable 空转不发 wantSys=1）与跨机播音/开麦外放真值表
    void TestRemoteSystemAudioSubscriptionPolicyAndIdleGuard()
    {
        // 1. 纯布尔策略真值表
        // 空载（装有虚拟麦导致 captureLocalMic=true、AEC 开启、对端有外放，但无跨机输出路由且对端未订阅本机麦）-> 必须 false！
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
            /*peerSourceUnmuted=*/true,
            /*anyActiveLocalOutputRoutesPeer=*/false,
            /*aecEnabled=*/true,
            /*captureLocalMic=*/true,
            /*anyPeerWantsMic=*/false,
            /*anyActiveRemoteLoudspeakerRoutesPeer=*/true));

        // 正常跨机播音（本机输出路由对端且对端源未静音）-> 必须 true
        EXPECT_TRUE(AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
            true, true, false, false, false, false));

        // 对端源静音 -> 无论何种路由均必须 false
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
            false, true, true, true, true, true));

        // 跨机开麦外放（无跨机输出路由，但对端订阅本机麦 + 本机采麦 + AEC3 开启 + 对端活跃外放路由对端）-> 必须 true
        EXPECT_TRUE(AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
            true, false, true, true, true, true));

        // 对端订阅麦但对端无活跃外放（或 AEC 关闭 / 未采麦）-> 必须 false
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
            true, false, true, true, true, false));
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
            true, false, false, true, true, true));
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
            true, false, true, false, true, true));

        // 2. 完整状态与目录评估：还原真机实测空载场景
        AudioMixer::AudioEndpointDescriptor winMic{};
        winMic.globalId = "win::mic";
        winMic.hostId = "win";
        winMic.isInput = true;
        winMic.kind = AudioMixer::AudioEndpointKind::ExternalMic;
        winMic.isOnline = true;

        AudioMixer::AudioEndpointDescriptor winSpk{};
        winSpk.globalId = "win::spk";
        winSpk.hostId = "win";
        winSpk.isInput = false;
        winSpk.kind = AudioMixer::AudioEndpointKind::BuiltInSpeaker;
        winSpk.isOnline = true;

        AudioMixer::AudioEndpointDescriptor macSpk{};
        macSpk.globalId = "mac::spk";
        macSpk.hostId = "mac";
        macSpk.isInput = false;
        macSpk.kind = AudioMixer::AudioEndpointKind::BuiltInSpeaker;
        macSpk.isOnline = true;

        AudioMixer::AudioEndpointDescriptor macHp{};
        macHp.globalId = "mac::hp";
        macHp.hostId = "mac";
        macHp.isInput = false;
        macHp.kind = AudioMixer::AudioEndpointKind::Headphones;
        macHp.isOnline = true;

        std::vector<AudioMixer::AudioEndpointDescriptor> catalog = { winMic, winSpk, macSpk, macHp };
        std::vector<std::string> const onlineHosts = { "win", "mac" };

        AudioMixer::DistributedAudioMixerState st{};
        st.activeMicGlobalId = "win::mic";
        st.micStates["win::mic"] = { 80, 80, false, { 1, "win" } };
        st.micReceivers["win"] = true;
        st.micReceivers["mac"] = true;
        st.hostSources["win"] = { 100, 100, false, { 1, "win" } };
        st.hostSources["mac"] = { 100, 100, false, { 1, "mac" } };
        st.outputDevices["win::spk"] = { 60, 60, false, { 1, "win" } };
        st.outputDevices["mac::spk"] = { 50, 50, false, { 1, "mac" } };
        st.outputDevices["mac::hp"] = { 50, 50, false, { 1, "mac" } };
        // 空载：Windows 扬声器只播 Windows，Mac 扬声器只播 Mac（无任何跨机输出路由）
        st.outputRoutes["win::spk"] = { "win" };
        st.outputRoutes["mac::spk"] = { "mac" };
        st.outputRoutes["mac::hp"] = {};

        // ① 空载 + Windows 装有 VB-Cable（hasVirtualMicSink=true）+ 自动 AEC3 开启 + Mac wantMic=false -> 严禁发 wantSys=1！
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
            st, catalog, onlineHosts, "win", "mac",
            /*anyPeerWantsMic=*/false,
            /*localHasVirtualMicSink=*/true,
            /*autoSpeakerAecEnabled=*/true));

        // ② 正常跨机播音：Windows 扬声器路由包含 Mac -> 必须发 wantSys=1
        {
            auto crossPlay = st;
            crossPlay.outputRoutes["win::spk"] = { "win", "mac" };
            EXPECT_TRUE(AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
                crossPlay, catalog, onlineHosts, "win", "mac",
                false, false, false));

            // 若 Mac 主机静音或音量为 0 -> 不订阅
            crossPlay.hostSources["mac"].muted = true;
            EXPECT_TRUE(!AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
                crossPlay, catalog, onlineHosts, "win", "mac",
                false, false, false));
            crossPlay.hostSources["mac"].muted = false;
            crossPlay.hostSources["mac"].volume = 0;
            EXPECT_TRUE(!AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
                crossPlay, catalog, onlineHosts, "win", "mac",
                false, false, false));
        }

        // ③ 跨机开麦外放：Mac 订阅本机麦（anyPeerWantsMic=true）+ Mac 外放活跃路由 Mac + AEC3 开启 -> 必须发 wantSys=1
        EXPECT_TRUE(AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
            st, catalog, onlineHosts, "win", "mac",
            /*anyPeerWantsMic=*/true,
            /*localHasVirtualMicSink=*/false,
            /*autoSpeakerAecEnabled=*/true));

        // 关闭自动 AEC3 -> 不因 AEC3 订阅
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
            st, catalog, onlineHosts, "win", "mac",
            true, true, false));

        // 本机麦静音 -> 不因 AEC3 订阅
        {
            auto micMuted = st;
            micMuted.micStates["win::mic"].muted = true;
            EXPECT_TRUE(!AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
                micMuted, catalog, onlineHosts, "win", "mac",
                true, true, true));
        }

        // ④ 对端扬声器已静音 / 音量为 0 / 离线 / 断连挂起 / 仅耳机发声 -> 均不得触发 AEC3 订阅
        {
            auto macMuted = st;
            macMuted.outputDevices["mac::spk"].muted = true;
            EXPECT_TRUE(!AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
                macMuted, catalog, onlineHosts, "win", "mac", true, true, true));

            auto macZeroVol = st;
            macZeroVol.outputDevices["mac::spk"].volume = 0;
            EXPECT_TRUE(!AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
                macZeroVol, catalog, onlineHosts, "win", "mac", true, true, true));

            auto catOffline = catalog;
            catOffline[2].isOnline = false;
            EXPECT_TRUE(!AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
                st, catOffline, onlineHosts, "win", "mac", true, true, true));

            auto catSuspended = catalog;
            catSuspended[2].isSuspendedByDisconnect = true;
            EXPECT_TRUE(!AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
                st, catSuspended, onlineHosts, "win", "mac", true, true, true));

            // 对端主机不在 onlineHosts 中 -> 不订阅
            EXPECT_TRUE(!AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
                st, catalog, { "win" }, "win", "mac", true, true, true));

            // 对端仅个人耳机路由 Mac（无外放扬声器）-> 不触发 AEC3 订阅
            auto macHpOnly = st;
            macHpOnly.outputRoutes["mac::spk"] = {};
            macHpOnly.outputRoutes["mac::hp"] = { "mac" };
            EXPECT_TRUE(!AudioMixer::StateReducer::ShouldSubscribeRemoteSystemAudio(
                macHpOnly, catalog, onlineHosts, "win", "mac", true, true, true));
        }
    }

    // 39. PureSoftwareDigital 直通旁路、同名外接多屏极简后缀、WASAPI QPC 捕获时间戳与 Rust 槽位释放/遥测
    void TestDirectBypassPureSoftwareDuplicateDisplaysQpcAndRustTelemetry()
    {
        // 1. ShouldUseDirectHardwareBypass: PureSoftwareDigital 音量 < 100 必须返回 false，== 100 返回 true
        std::vector<std::string> const defaultOnly = { "win::def-display" };
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldUseDirectHardwareBypass(
            false, false, defaultOnly, "win::def-display", 100, false,
            AudioMixer::OutputGainControlMode::PureSoftwareDigital, 99));
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldUseDirectHardwareBypass(
            false, false, defaultOnly, "win::def-display", 100, false,
            AudioMixer::OutputGainControlMode::PureSoftwareDigital, 50));
        EXPECT_TRUE(AudioMixer::StateReducer::ShouldUseDirectHardwareBypass(
            false, false, defaultOnly, "win::def-display", 100, false,
            AudioMixer::OutputGainControlMode::PureSoftwareDigital, 100));
        // 硬件可调端点在输出音量 < 100 时仍允许满幅直通
        EXPECT_TRUE(AudioMixer::StateReducer::ShouldUseDirectHardwareBypass(
            false, false, defaultOnly, "win::def-display", 100, false,
            AudioMixer::OutputGainControlMode::OsEndpointHardware, 45));

        auto hasEmojiByte = [](std::string const& s) noexcept -> bool {
            for (unsigned char c : s)
            {
                if (c >= 0xF0u) return true; // 4-byte UTF-8 (Emoji plane)
            }
            return false;
        };

        // 2A. BindDisplaySpeakersInPlace: 两台同名外接屏（接口不同 HDMI vs DP）-> 附加简洁接口后缀，无 Emoji
        {
            AudioMixer::AudioEndpointDescriptor d1{};
            d1.globalId = "win::wasapi-hdmi";
            d1.hostId = "win";
            d1.platformUid = "wasapi-hdmi";
            d1.displayName = "Redmi G Pro 27U (HDMI Audio)";
            d1.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;

            AudioMixer::AudioEndpointDescriptor d2{};
            d2.globalId = "win::wasapi-dp";
            d2.hostId = "win";
            d2.platformUid = "wasapi-dp";
            d2.displayName = "Redmi G Pro 27U (DisplayPort Audio)";
            d2.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;

            std::vector<AudioMixer::AudioEndpointDescriptor> outs = { d1, d2 };
            std::vector<AudioMixer::OnlineDisplaySpeakerTarget> displays = {
                { "XMI-1", "Redmi G Pro 27U", true, false, true, {}, {}, {}, false },
                { "XMI-2", "Redmi G Pro 27U", true, false, true, {}, {}, {}, false },
            };
            EXPECT_EQ(AudioMixer::BindDisplaySpeakersInPlace(outs, displays), 2u);
            EXPECT_TRUE(outs[0].displayName != outs[1].displayName);
            EXPECT_EQ(outs[0].displayName, "Redmi G Pro 27U (HDMI)");
            EXPECT_EQ(outs[1].displayName, "Redmi G Pro 27U (DP)");
            EXPECT_TRUE(!hasEmojiByte(outs[0].displayName));
            EXPECT_TRUE(!hasEmojiByte(outs[1].displayName));
        }

        // 2B. BindDisplaySpeakersInPlace: 两台同名外接屏（无区分接口信息）-> 附加稳定序号 #1 / #2，无 Emoji
        {
            AudioMixer::AudioEndpointDescriptor d1{};
            d1.globalId = "win::mon-b";
            d1.hostId = "win";
            d1.platformUid = "mon-b";
            d1.displayName = "Studio Monitor (NVIDIA High Definition Audio)";
            d1.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;

            AudioMixer::AudioEndpointDescriptor d2{};
            d2.globalId = "win::mon-a";
            d2.hostId = "win";
            d2.platformUid = "mon-a";
            d2.displayName = "Studio Monitor (AMD High Definition Audio)";
            d2.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;

            std::vector<AudioMixer::AudioEndpointDescriptor> outs = { d1, d2 };
            std::vector<AudioMixer::OnlineDisplaySpeakerTarget> displays = {
                { "MON-2", "Studio Monitor", false, true, true, {}, {}, {}, false },
                { "MON-1", "Studio Monitor", false, true, true, {}, {}, {}, false },
            };
            EXPECT_EQ(AudioMixer::BindDisplaySpeakersInPlace(outs, displays), 2u);
            EXPECT_TRUE(outs[0].displayName != outs[1].displayName);
            EXPECT_EQ(outs[1].displayName, "Studio Monitor #1");
            EXPECT_EQ(outs[0].displayName, "Studio Monitor #2");
            EXPECT_TRUE(!hasEmojiByte(outs[0].displayName));
            EXPECT_TRUE(!hasEmojiByte(outs[1].displayName));
        }

        // 3. WASAPI 硬件 QPC 捕获时间戳换算、500ms 异常窗口兜底与双包单调推进
        {
            // 正常 100ns QPC 在 500ms 窗口内 -> 采用硬件 QPC
            int64_t const ts1 = AudioMixer::ResolveWasapiCaptureMonoUs(
                100000000ULL, /*fallbackNowUs=*/10005000LL, /*lastCaptureMonoUs=*/0LL, 480u, 48000u);
            EXPECT_EQ(ts1, 10000000LL);

            // 连续下一包硬件 QPC 正常推进 10ms
            int64_t const ts2 = AudioMixer::ResolveWasapiCaptureMonoUs(
                100100000ULL, 10015000LL, ts1, 480u, 48000u);
            EXPECT_EQ(ts2, 10010000LL);

            // 同一次循环连续排空双包打相同 QPC -> 强制严格单调推进 +10ms
            int64_t const tsDup = AudioMixer::ResolveWasapiCaptureMonoUs(
                100100000ULL, 10015000LL, ts2, 480u, 48000u);
            EXPECT_EQ(tsDup, ts2 + 10000LL);

            // 越界异常 QPC（偏离 fallback > 500ms）且无历史基准 -> 回落 fallbackNowUs
            int64_t const tsOutOfWindow = AudioMixer::ResolveWasapiCaptureMonoUs(
                999000000000ULL, 20000000LL, 0LL, 480u, 48000u);
            EXPECT_EQ(tsOutOfWindow, 20000000LL);

            // qpcPos100ns == 0 连续双包在相同 fallbackNowUs 排空 -> 严格单调递增不撞车
            int64_t const tsZero1 = AudioMixer::ResolveWasapiCaptureMonoUs(
                0ULL, 30000000LL, 0LL, 240u, 48000u);
            int64_t const tsZero2 = AudioMixer::ResolveWasapiCaptureMonoUs(
                0ULL, 30000000LL, tsZero1, 240u, 48000u);
            EXPECT_EQ(tsZero1, 30000000LL);
            EXPECT_EQ(tsZero2, 30005000LL);
        }

        // 4. RustAudioSyncBridge::ReleaseLocalEndpoint & ReadEndpointTelemetry（含 UINT32_MAX 汇总与未初始化守卫）
        {
            AudioMixer::RustAudioSyncBridge uninitBridge;
            MdAudioEndpointTelemetry tel{};
            EXPECT_EQ(uninitBridge.ReleaseLocalEndpoint(2u), MD_ERR_NOT_INITIALIZED);
            EXPECT_EQ(uninitBridge.ReadEndpointTelemetry(UINT32_MAX, tel), MD_ERR_NOT_INITIALIZED);

            AudioMixer::RustAudioSyncBridge bridge;
            EXPECT_EQ(bridge.Create("11111111-2222-3333-4444-555555555555", "WinTest", "windows"), MD_OK);
            const MdAudioRenderContext* renderCtx = nullptr;
            EXPECT_EQ(bridge.RegisterLocalEndpoint(
                2u, false, 48000u, 2u, 10000u, "win::spk-test", nullptr, &renderCtx), MD_OK);
            EXPECT_TRUE(renderCtx != nullptr);

            // 渲染 240 帧后读取单槽与全活跃端点汇总遥测
            std::vector<float> renderOut(240u * 2u, 0.0f);
            MdRenderResult const rr = AudioMixer::RustAudioSyncBridge::RenderMixRt(
                renderCtx, 2u, renderOut.data(), 240u, AudioMixer::NowHostMonoUs() + 10000LL);
            EXPECT_EQ(rr.frames_written, 240u);

            MdAudioEndpointTelemetry slotTel{};
            EXPECT_EQ(bridge.ReadEndpointTelemetry(2u, slotTel), MD_OK);
            EXPECT_TRUE(slotTel.rendered_frames >= 240u);

            MdAudioEndpointTelemetry aggTel{};
            EXPECT_EQ(bridge.ReadEndpointTelemetry(UINT32_MAX, aggTel), MD_OK);
            EXPECT_TRUE(aggTel.rendered_frames >= 240u);

            // 释放端点槽位后重注册同一槽位应成功且无旧遥测残余
            EXPECT_EQ(bridge.ReleaseLocalEndpoint(2u), MD_OK);
            const MdAudioRenderContext* renderCtx2 = nullptr;
            EXPECT_EQ(bridge.RegisterLocalEndpoint(
                2u, false, 48000u, 2u, 12000u, "win::spk-reused", nullptr, &renderCtx2), MD_OK);
            EXPECT_TRUE(renderCtx2 != nullptr);
            MdAudioEndpointTelemetry freshTel{};
            EXPECT_EQ(bridge.ReadEndpointTelemetry(2u, freshTel), MD_OK);
            EXPECT_EQ(freshTel.rendered_frames, 0u);
        }

        // 5. AudioTelemetrySnapshot::lateDrops 在 30s 遥测心跳中完整透传
        {
            AudioMixer::AudioTelemetryHeartbeatFormatter formatter;
            AudioMixer::AudioTelemetrySnapshot snap{};
            snap.isDirectBypass = true;
            snap.activeRenderSlots = 0u;
            snap.lateDrops = 7u;
            auto const line = formatter.FormatIfActive(snap);
            EXPECT_TRUE(line.has_value());
            EXPECT_TRUE(line->find("lateDrop=7") != std::string::npos);
        }
    }

    // 40. M5 实机音频修复：P0-3 Loopback/Session 互斥硬不变量、P0-4 默认输出防二次衰减、P1-5 探针前置信号门控与 bypass 虚拟麦停转
    void TestM5RealDeviceAudioInvariantsAndGuards()
    {
        // 1. P0-3 硬不变量：穷举全部 512 种组合，严禁同时出现 needLoopback && shouldSuppressNonSelfDefaultSessions
        for (int mask = 0; mask < (1 << 9); ++mask)
        {
            bool const bypass = (mask & (1 << 0)) != 0;
            bool const defRoutedLocal = (mask & (1 << 1)) != 0;
            bool const defHasRemote = (mask & (1 << 2)) != 0;
            bool const otherNeedLb = (mask & (1 << 3)) != 0;
            bool const remoteSubSys = (mask & (1 << 4)) != 0;
            bool const localMuted = (mask & (1 << 5)) != 0;
            bool const wantAec = (mask & (1 << 6)) != 0;
            bool const defIsSpk = (mask & (1 << 7)) != 0;
            bool const rustTakeover = (mask & (1 << 8)) != 0;

            auto const d = AudioMixer::ResolveWindowsDefaultOutputPolicyWithRustTakeover(
                bypass, defRoutedLocal, defHasRemote, otherNeedLb, remoteSubSys,
                localMuted, wantAec, defIsSpk, rustTakeover);

            EXPECT_TRUE(!(d.needLoopback && d.shouldSuppressNonSelfDefaultSessions));
            EXPECT_TRUE(!d.defaultSlotUsesLocalLoopback);
        }

        // 1a. 多屏扇出（默认 + 副屏同时播本机音，rustLocalSyncTakeover=true）：
        //     必须开 Loopback、绝不静音非本进程会话、绝不空建默认槽位、绝不重复回放本机音
        {
            auto const d = AudioMixer::ResolveWindowsDefaultOutputPolicyWithRustTakeover(
                /*bypass=*/false, /*defLocal=*/true, /*defRemote=*/false,
                /*otherNeedLb=*/true, /*remoteSubSys=*/false, /*localMuted=*/false,
                /*wantAec=*/false, /*defIsSpk=*/true, /*rustTakeover=*/true);
            EXPECT_TRUE(d.needLoopback);
            EXPECT_TRUE(!d.shouldSuppressNonSelfDefaultSessions);
            EXPECT_TRUE(!d.defaultSlotUsesLocalLoopback);
            EXPECT_TRUE(!d.needDefaultRenderSlot);
            EXPECT_TRUE(!d.shouldSilenceDefault);
        }

        // 1b. 默认 + 远端混音（rustLocalSyncTakeover=true）：
        //     需要默认槽位播远端音，本机直出不抑制会话、不在默认槽位重复播本机音
        {
            auto const d = AudioMixer::ResolveWindowsDefaultOutputPolicyWithRustTakeover(
                /*bypass=*/false, /*defLocal=*/true, /*defRemote=*/true,
                /*otherNeedLb=*/false, /*remoteSubSys=*/true, /*localMuted=*/false,
                /*wantAec=*/false, /*defIsSpk=*/true, /*rustTakeover=*/true);
            EXPECT_TRUE(d.needLoopback);
            EXPECT_TRUE(d.needDefaultRenderSlot);
            EXPECT_TRUE(!d.defaultSlotUsesLocalLoopback);
            EXPECT_TRUE(!d.shouldSuppressNonSelfDefaultSessions);
        }

        // 1c. 默认仅播远端 Mac 音源且无需本机 Loopback -> 允许抑制非本进程会话防串音
        {
            auto const d = AudioMixer::ResolveWindowsDefaultOutputPolicyWithRustTakeover(
                /*bypass=*/false, /*defLocal=*/false, /*defRemote=*/true,
                /*otherNeedLb=*/false, /*remoteSubSys=*/false, /*localMuted=*/false,
                /*wantAec=*/false, /*defIsSpk=*/true, /*rustTakeover=*/false);
            EXPECT_TRUE(!d.needLoopback);
            EXPECT_TRUE(d.needDefaultRenderSlot);
            EXPECT_TRUE(d.shouldSuppressNonSelfDefaultSessions);
        }

        // 1d. 软增益默认输出（PureSoftwareDigital, rustLocalSyncTakeover=true）：
        //     不静音非本进程会话，不空建默认槽位重复播本机音
        {
            auto const d = AudioMixer::ResolveWindowsDefaultOutputPolicyWithRustTakeover(
                /*bypass=*/false, /*defLocal=*/true, /*defRemote=*/false,
                /*otherNeedLb=*/false, /*remoteSubSys=*/false, /*localMuted=*/false,
                /*wantAec=*/false, /*defIsSpk=*/true, /*rustTakeover=*/true);
            EXPECT_TRUE(!d.shouldSuppressNonSelfDefaultSessions);
            EXPECT_TRUE(!d.defaultSlotUsesLocalLoopback);
            EXPECT_TRUE(!d.needDefaultRenderSlot);
        }

        // 2. P0-4 默认输出防 localHostVol² 二次衰减验证
        {
            // 纯硬件直通本机音：硬件承担 round(50 * 80 / 100) = 40
            EXPECT_EQ(AudioMixer::ComputeWindowsDefaultHardwareTargetPercent(
                50, false, 80, false,
                AudioMixer::OutputGainControlMode::OsEndpointHardware,
                true, false, /*defaultLocalUsesSoftwareGain=*/false), 40);

            // 若软件/Rust 已施加本地源数字增益：硬件只设 outVol=80，绝不再乘 localHostVol
            EXPECT_EQ(AudioMixer::ComputeWindowsDefaultHardwareTargetPercent(
                50, false, 80, false,
                AudioMixer::OutputGainControlMode::OsEndpointHardware,
                true, false, /*defaultLocalUsesSoftwareGain=*/true), 80);

            // PureSoftwareDigital 模式作为默认输出且未走软件本地增益（Windows AudioDG OS 端点控制）：
            // 纯本机直出由 OS 端点承担 round(50 * 60 / 100) = 30，混入远端时 OS 端点承担 outVol = 60；
            // 仅当软件/Rust 实际接管默认输出本地源增益时 OS 硬件才保持 100%。
            EXPECT_EQ(AudioMixer::ComputeWindowsDefaultHardwareTargetPercent(
                50, false, 60, false,
                AudioMixer::OutputGainControlMode::PureSoftwareDigital,
                true, false, /*defaultLocalUsesSoftwareGain=*/false), 30);
            EXPECT_EQ(AudioMixer::ComputeWindowsDefaultHardwareTargetPercent(
                50, false, 60, false,
                AudioMixer::OutputGainControlMode::PureSoftwareDigital,
                true, true, /*defaultLocalUsesSoftwareGain=*/false), 60);
            EXPECT_EQ(AudioMixer::ComputeWindowsDefaultHardwareTargetPercent(
                50, false, 60, false,
                AudioMixer::OutputGainControlMode::PureSoftwareDigital,
                true, false, /*defaultLocalUsesSoftwareGain=*/true), 100);

            // 默认输出同时混入远端音：硬件只设 outVol=80，避免把 localHostVol 误乘到远端音上
            EXPECT_EQ(AudioMixer::ComputeWindowsDefaultHardwareTargetPercent(
                50, false, 80, false,
                AudioMixer::OutputGainControlMode::OsEndpointHardware,
                true, true, /*defaultLocalUsesSoftwareGain=*/false), 80);
        }

        // 3. P1-5 Level-1 静音存活探针：无前置信号（<= 1e-4f）时严禁激活，超时 60ms 绝不得误判为 Survived
        {
            AudioMixer::LoopbackMuteSurvivabilityProbe probe;
            probe.Begin(1000u, 0.0f);
            EXPECT_TRUE(!probe.IsActive());
            EXPECT_TRUE(!probe.HadPreMuteSignal());
            EXPECT_EQ(probe.ObserveSample(1030u, 0.0f), AudioMixer::LoopbackMuteSurvivabilityProbe::Verdict::Pending);
            EXPECT_EQ(probe.ObserveSample(1100u, 0.0f), AudioMixer::LoopbackMuteSurvivabilityProbe::Verdict::Pending);
            EXPECT_EQ(probe.CurrentVerdict(), AudioMixer::LoopbackMuteSurvivabilityProbe::Verdict::Pending);

            // 略低于阈值（1e-4f）同样不得激活或误判 Survived
            probe.Begin(2000u, 1e-4f);
            EXPECT_TRUE(!probe.IsActive());
            EXPECT_EQ(probe.ObserveSample(2100u, 0.0f), AudioMixer::LoopbackMuteSurvivabilityProbe::Verdict::Pending);

            // 有真实前置信号（> 1e-4f）且静音后 60ms 能量归零 -> 准确判定 KilledByDriver
            probe.Begin(3000u, 0.05f);
            EXPECT_TRUE(probe.IsActive());
            EXPECT_TRUE(probe.HadPreMuteSignal());
            EXPECT_EQ(probe.ObserveSample(3059u, 0.0f), AudioMixer::LoopbackMuteSurvivabilityProbe::Verdict::Pending);
            EXPECT_EQ(probe.ObserveSample(3060u, 0.0f), AudioMixer::LoopbackMuteSurvivabilityProbe::Verdict::KilledByDriver);
            EXPECT_TRUE(!probe.IsActive());

            // 有真实前置信号且静音后仍观测到非零能量 -> 判定 Survived
            probe.Begin(4000u, 0.05f);
            EXPECT_TRUE(probe.IsActive());
            EXPECT_EQ(probe.ObserveSample(4020u, 0.02f), AudioMixer::LoopbackMuteSurvivabilityProbe::Verdict::Survived);
            EXPECT_TRUE(!probe.IsActive());
            EXPECT_TRUE(probe.HadPreMuteSignal());
        }

        // 4. P1-5 bypass 模式下停止物理麦与虚拟麦 24/7 空转，同时保留跨机共享/来流/校准路径
        {
            // 纯单机 bypass 空闲（即使存在虚拟麦驱动且 localRecvMic 误为 true）：物理麦与虚拟麦必须全部停转
            auto const idleBypass = AudioMixer::ComputeWindowsMicPipelinePolicy(
                /*bypass=*/true, /*hasLocalMicUid=*/true, /*micMutedNow=*/false,
                /*calibrating=*/false, /*hasRemoteMicSub=*/false, /*hasRemoteMicReceiver=*/false,
                /*hasIncomingRemoteMic=*/false, /*explicitLocalMicSharingNeeded=*/false,
                /*localRecvMic=*/true, /*hasVirtualMicSink=*/true, /*hasActiveMicGlobalId=*/true);
            EXPECT_TRUE(!idleBypass.needMicCapture);
            EXPECT_TRUE(!idleBypass.needVirtualMicRender);

            // 跨机远端订阅本机麦克风（即使系统音仍在 bypass）：物理麦必须正常拉起
            auto const remoteSub = AudioMixer::ComputeWindowsMicPipelinePolicy(
                /*bypass=*/true, /*hasLocalMicUid=*/true, /*micMutedNow=*/false,
                /*calibrating=*/false, /*hasRemoteMicSub=*/true, /*hasRemoteMicReceiver=*/true,
                /*hasIncomingRemoteMic=*/false, /*explicitLocalMicSharingNeeded=*/false,
                /*localRecvMic=*/false, /*hasVirtualMicSink=*/true, /*hasActiveMicGlobalId=*/true);
            EXPECT_TRUE(remoteSub.needMicCapture);
            EXPECT_TRUE(!remoteSub.needVirtualMicRender);

            // 接收对端远端主麦（即使系统音在 bypass）：虚拟麦必须正常拉起
            auto const incomingRemote = AudioMixer::ComputeWindowsMicPipelinePolicy(
                /*bypass=*/true, /*hasLocalMicUid=*/false, /*micMutedNow=*/false,
                /*calibrating=*/false, /*hasRemoteMicSub=*/false, /*hasRemoteMicReceiver=*/false,
                /*hasIncomingRemoteMic=*/true, /*explicitLocalMicSharingNeeded=*/false,
                /*localRecvMic=*/true, /*hasVirtualMicSink=*/true, /*hasActiveMicGlobalId=*/true);
            EXPECT_TRUE(!incomingRemote.needMicCapture);
            EXPECT_TRUE(incomingRemote.needVirtualMicRender);

            // 声学 Chirp 标定进行中：即使闭麦且 bypass 也必须拉起物理麦
            auto const calMic = AudioMixer::ComputeWindowsMicPipelinePolicy(
                /*bypass=*/true, /*hasLocalMicUid=*/true, /*micMutedNow=*/true,
                /*calibrating=*/true, /*hasRemoteMicSub=*/false, /*hasRemoteMicReceiver=*/false,
                /*hasIncomingRemoteMic=*/false, /*explicitLocalMicSharingNeeded=*/false,
                /*localRecvMic=*/false, /*hasVirtualMicSink=*/true, /*hasActiveMicGlobalId=*/true);
            EXPECT_TRUE(calMic.needMicCapture);
            EXPECT_TRUE(!calMic.needVirtualMicRender);

            // 显式跨机互享（已连接对端且用户显式打开本机接收）：物理麦与虚拟麦均正常拉起
            auto const explicitShare = AudioMixer::ComputeWindowsMicPipelinePolicy(
                /*bypass=*/true, /*hasLocalMicUid=*/true, /*micMutedNow=*/false,
                /*calibrating=*/false, /*hasRemoteMicSub=*/false, /*hasRemoteMicReceiver=*/false,
                /*hasIncomingRemoteMic=*/false, /*explicitLocalMicSharingNeeded=*/true,
                /*localRecvMic=*/true, /*hasVirtualMicSink=*/true, /*hasActiveMicGlobalId=*/true);
            EXPECT_TRUE(explicitShare.needMicCapture);
            EXPECT_TRUE(explicitShare.needVirtualMicRender);
        }
    }

    // 42. 0x41 AudioCatalogSync physicalDisplayKey 往返编解码与旧版 JSON 兼容
    void TestAudioCatalogPhysicalDisplayKeyRoundTripAndLegacyCompat()
    {
        AudioMixer::AudioCatalogSyncPacket cat{};
        cat.hostId = "win-host-1";
        cat.catalogRev = 9;
        cat.hasVirtualMicSink = false;

        AudioMixer::AudioEndpointDescriptor dispEp{};
        dispEp.globalId = AudioMixer::MakeDeviceGlobalId("win-host-1", "wasapi-hdmi-1");
        dispEp.hostId = "win-host-1";
        dispEp.hostShortName = "mpc";
        dispEp.platformUid = "wasapi-hdmi-1";
        dispEp.displayName = "Mi Monitor";
        dispEp.isInput = false;
        dispEp.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
        dispEp.gainMode = AudioMixer::OutputGainControlMode::SmartMonitorBleAdb;
        dispEp.linkedDisplayKey = "smart-profile-1";
        dispEp.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#5&1111&0&UID4352#{e6f07b5f})";
        cat.outputs.push_back(dispEp);

        AudioMixer::AudioEndpointDescriptor hpEp{};
        hpEp.globalId = AudioMixer::MakeDeviceGlobalId("win-host-1", "wasapi-hp-1");
        hpEp.hostId = "win-host-1";
        hpEp.hostShortName = "mpc";
        hpEp.platformUid = "wasapi-hp-1";
        hpEp.displayName = "AirPods";
        hpEp.isInput = false;
        hpEp.kind = AudioMixer::AudioEndpointKind::Headphones;
        hpEp.gainMode = AudioMixer::OutputGainControlMode::OsEndpointHardware;
        cat.outputs.push_back(hpEp);

        std::string const encoded = AudioMixer::SerializeAudioCatalogSync(cat);
        EXPECT_TRUE(encoded.find("\"physicalDisplayKey\"") != std::string::npos);

        auto decoded = AudioMixer::ParseAudioCatalogSync(encoded);
        EXPECT_TRUE(decoded.has_value());
        EXPECT_EQ(decoded->outputs.size(), 2u);
        EXPECT_EQ(decoded->outputs[0].linkedDisplayKey, std::optional<std::string>("smart-profile-1"));
        EXPECT_EQ(decoded->outputs[0].physicalDisplayKey, dispEp.physicalDisplayKey);
        EXPECT_TRUE(!decoded->outputs[1].physicalDisplayKey.has_value());
        EXPECT_EQ(*decoded, cat);

        // 旧版 0x41 报文缺省 physicalDisplayKey 字段及显式 null 均安全反序列化为 std::nullopt
        std::string const legacyJson =
            R"({"hostId":"mac-host-1","catalogRev":3,"hasVirtualMicSink":false,"virtualMicName":"","mics":[],"outputs":[)"
            R"({"globalId":"mac-host-1::ca-1","hostId":"mac-host-1","hostShortName":"Mac","platformUid":"ca-1",)"
            R"("displayName":"Mi Monitor","isInput":false,"kind":"displaySpeaker","gainMode":"pureSoftwareDigital",)"
            R"("linkedDisplayKey":"old-link","isOnline":true,"isSuspendedByDisconnect":false},)"
            R"({"globalId":"mac-host-1::ca-2","hostId":"mac-host-1","hostShortName":"Mac","platformUid":"ca-2",)"
            R"("displayName":"Built-in","isInput":false,"kind":"builtInSpeaker","gainMode":"osEndpointHardware",)"
            R"("linkedDisplayKey":null,"physicalDisplayKey":null,"isOnline":true,"isSuspendedByDisconnect":false}]})";
        auto legacyParsed = AudioMixer::ParseAudioCatalogSync(legacyJson);
        EXPECT_TRUE(legacyParsed.has_value());
        EXPECT_EQ(legacyParsed->outputs.size(), 2u);
        EXPECT_EQ(legacyParsed->outputs[0].linkedDisplayKey, std::optional<std::string>("old-link"));
        EXPECT_TRUE(!legacyParsed->outputs[0].physicalDisplayKey.has_value());
        EXPECT_TRUE(!legacyParsed->outputs[1].physicalDisplayKey.has_value());
    }

    // 43. ContainerID（优先于名称、忽略大小写与全零 GUID）+ transportFamily(HDMI vs DP) + 软断开目标绑定
    void TestContainerIdAndTransportFamilyDisplaySpeakerBinding()
    {
        // Case A: 两块同名显示器，ContainerID 精确匹配优先于名称且忽略大小写/大括号
        {
            std::vector<AudioMixer::AudioEndpointDescriptor> outputs;
            AudioMixer::AudioEndpointDescriptor epA{};
            epA.globalId = "win::uid-a";
            epA.hostId = "win";
            epA.platformUid = "uid-a";
            epA.displayName = "NVIDIA High Definition Audio";
            epA.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
            outputs.push_back(epA);

            AudioMixer::AudioEndpointDescriptor epB{};
            epB.globalId = "win::uid-b";
            epB.hostId = "win";
            epB.platformUid = "uid-b";
            epB.displayName = "NVIDIA High Definition Audio";
            epB.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
            outputs.push_back(epB);

            std::vector<AudioMixer::OnlineDisplaySpeakerTarget> targets;
            AudioMixer::OnlineDisplaySpeakerTarget t1{};
            t1.displayId = "mon-1";
            t1.friendlyName = "Mi Monitor";
            t1.supportsBleOrAdb = true;
            t1.containerId = "11111111-2222-3333-4444-555555555555";
            t1.transportFamily = "dp";
            t1.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#UID_1)";
            targets.push_back(t1);

            AudioMixer::OnlineDisplaySpeakerTarget t2{};
            t2.displayId = "mon-2";
            t2.friendlyName = "Mi Monitor";
            t2.supportsDdc = true;
            t2.containerId = "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee";
            t2.transportFamily = "hdmi";
            t2.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#UID_2)";
            targets.push_back(t2);

            std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints;
            // 故意交叉：uid-a 对应 t2（带大括号大写 GUID），uid-b 对应 t1
            hints["uid-a"] = AudioMixer::LocalSpeakerHardwareHint{
                "{AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE}", "hdmi", "Mi Monitor"
            };
            hints["uid-b"] = AudioMixer::LocalSpeakerHardwareHint{
                "11111111-2222-3333-4444-555555555555", "dp", "Mi Monitor"
            };

            size_t const bound = AudioMixer::BindDisplaySpeakersInPlace(outputs, targets, hints);
            EXPECT_EQ(bound, 2u);
            EXPECT_EQ(outputs[0].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#UID_2)"));
            EXPECT_EQ(outputs[0].linkedDisplayKey, std::optional<std::string>("mon-2"));
            EXPECT_EQ(outputs[0].gainMode, AudioMixer::OutputGainControlMode::DdcHardwareVcp62);
            EXPECT_EQ(outputs[1].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#UID_1)"));
            EXPECT_EQ(outputs[1].linkedDisplayKey, std::optional<std::string>("mon-1"));
            EXPECT_EQ(outputs[1].gainMode, AudioMixer::OutputGainControlMode::SmartMonitorBleAdb);
        }

        // Case B: 全零 GUID 被过滤，退化到 Tier 2 transportFamily (HDMI vs DP) 精确区分两块同名 Mi Monitor
        {
            std::vector<AudioMixer::AudioEndpointDescriptor> outputs;
            AudioMixer::AudioEndpointDescriptor epDp{};
            epDp.globalId = "win::uid-dp";
            epDp.hostId = "win";
            epDp.platformUid = "uid-dp";
            epDp.displayName = "Mi Monitor";
            epDp.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
            outputs.push_back(epDp);

            AudioMixer::AudioEndpointDescriptor epHdmi{};
            epHdmi.globalId = "win::uid-hdmi";
            epHdmi.hostId = "win";
            epHdmi.platformUid = "uid-hdmi";
            epHdmi.displayName = "Mi Monitor";
            epHdmi.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
            outputs.push_back(epHdmi);

            std::vector<AudioMixer::OnlineDisplaySpeakerTarget> targets;
            AudioMixer::OnlineDisplaySpeakerTarget tHdmi{};
            tHdmi.displayId = "mon-hdmi";
            tHdmi.friendlyName = "Mi Monitor";
            tHdmi.supportsDdc = true;
            tHdmi.containerId = "{00000000-0000-0000-0000-000000000000}";
            tHdmi.transportFamily = "hdmi";
            tHdmi.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#HDMI_PORT)";
            targets.push_back(tHdmi);

            AudioMixer::OnlineDisplaySpeakerTarget tDp{};
            tDp.displayId = "mon-dp";
            tDp.friendlyName = "Mi Monitor";
            tDp.supportsDdc = true;
            tDp.containerId = "00000000-0000-0000-0000-000000000000";
            tDp.transportFamily = "dp";
            tDp.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#DP_PORT)";
            targets.push_back(tDp);

            std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints;
            hints["uid-dp"] = AudioMixer::LocalSpeakerHardwareHint{
                "{00000000-0000-0000-0000-000000000000}", "dp", "Mi Monitor"
            };
            hints["uid-hdmi"] = AudioMixer::LocalSpeakerHardwareHint{
                "00000000-0000-0000-0000-000000000000", "hdmi", "Mi Monitor"
            };

            size_t const bound = AudioMixer::BindDisplaySpeakersInPlace(outputs, targets, hints);
            EXPECT_EQ(bound, 2u);
            EXPECT_EQ(outputs[0].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#DP_PORT)"));
            EXPECT_EQ(outputs[1].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#HDMI_PORT)"));
        }

        // Case C: 软断开非活跃目标仍保留 physicalDisplayKey 且强制 PureSoftwareDigital
        {
            std::vector<AudioMixer::AudioEndpointDescriptor> outputs;
            AudioMixer::AudioEndpointDescriptor epSoft{};
            epSoft.globalId = "win::uid-soft";
            epSoft.hostId = "win";
            epSoft.platformUid = "uid-soft";
            epSoft.displayName = "Mi Monitor";
            epSoft.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
            outputs.push_back(epSoft);

            AudioMixer::OnlineDisplaySpeakerTarget tInact{};
            tInact.friendlyName = "Mi Monitor";
            tInact.supportsBleOrAdb = true; // 即使标志位为 true，非活跃目标也必须降级 PureSoftwareDigital
            tInact.containerId = "99999999-8888-7777-6666-555555555555";
            tInact.transportFamily = "hdmi";
            tInact.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#SOFT_OFF)";
            tInact.isInactive = true;

            std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints;
            hints["uid-soft"] = AudioMixer::LocalSpeakerHardwareHint{
                "99999999-8888-7777-6666-555555555555", "hdmi", "Mi Monitor"
            };

            size_t const bound = AudioMixer::BindDisplaySpeakersInPlace(outputs, { tInact }, hints);
            EXPECT_EQ(bound, 1u);
            EXPECT_EQ(outputs[0].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#SOFT_OFF)"));
            EXPECT_EQ(outputs[0].gainMode, AudioMixer::OutputGainControlMode::PureSoftwareDigital);
        }
    }

    // 44. 物理拓扑驱动音频归一（6 端点 -> 4 端点零重复、M.name 投影、隐藏 inactive、禁静音共享功放守卫）
    void TestPhysicalTopologyAudioNormalizationAndNoSharedAmpMute()
    {
        PhysicalTopology::ResolvedPhysicalTopology topo{};

        // 共享显示器 1: "Mi Monitor (2)"，Mac 端活跃，Windows 端非活跃
        PhysicalTopology::ResolvedPhysicalMonitor mon1{};
        mon1.stableKey = "grp:m1";
        mon1.groupId = "m1";
        mon1.name = "Mi Monitor (2)";
        mon1.merged = true;
        mon1.endpointKeys = { R"(win|\\?\DISPLAY#M1)", "mac|CG-M1" };
        mon1.ports = {
            PhysicalTopology::ResolvedPhysicalPort{ "p-m1-win", "grp:m1", "DP", "dp", 0, std::string("win"), std::string(R"(win|\\?\DISPLAY#M1)"), true, false, true, true },
            PhysicalTopology::ResolvedPhysicalPort{ "p-m1-mac", "grp:m1", "HDMI", "hdmi", 1, std::string("mac"), std::string("mac|CG-M1"), true, true, true, true },
        };
        topo.monitors.push_back(mon1);

        // 共享显示器 2: "Mi Monitor"，Windows 端活跃，Mac 端非活跃
        PhysicalTopology::ResolvedPhysicalMonitor mon2{};
        mon2.stableKey = "grp:m2";
        mon2.groupId = "m2";
        mon2.name = "Mi Monitor";
        mon2.merged = true;
        mon2.endpointKeys = { R"(win|\\?\DISPLAY#M2)", "mac|CG-M2" };
        mon2.ports = {
            PhysicalTopology::ResolvedPhysicalPort{ "p-m2-win", "grp:m2", "DP", "dp", 0, std::string("win"), std::string(R"(win|\\?\DISPLAY#M2)"), true, true, true, true },
            PhysicalTopology::ResolvedPhysicalPort{ "p-m2-mac", "grp:m2", "HDMI", "hdmi", 1, std::string("mac"), std::string("mac|CG-M2"), true, false, true, true },
        };
        topo.monitors.push_back(mon2);

        // 独立已关闭显示器: standalone off -> 必须隐藏
        PhysicalTopology::ResolvedPhysicalMonitor monOff{};
        monOff.stableKey = "ep:win|OFF1";
        monOff.name = "Side Off";
        monOff.merged = false;
        monOff.off = true;
        monOff.endpointKeys = { "win|OFF1" };
        topo.monitors.push_back(monOff);

        auto makeOut = [](std::string host, std::string shortName, std::string uid, std::string name,
                          AudioMixer::AudioEndpointKind kind, std::optional<std::string> physKey) {
            AudioMixer::AudioEndpointDescriptor d{};
            d.globalId = AudioMixer::MakeDeviceGlobalId(host, uid);
            d.hostId = std::move(host);
            d.hostShortName = std::move(shortName);
            d.platformUid = std::move(uid);
            d.displayName = std::move(name);
            d.isInput = false;
            d.kind = kind;
            d.physicalDisplayKey = std::move(physKey);
            d.isOnline = true;
            return d;
        };

        // 原始 7 端点（4 共享屏端点 + 1 软断开独立屏 + 1 内置扬声器 + 1 耳机）-> 归一后应仅可见 4 端点
        std::vector<AudioMixer::AudioEndpointDescriptor> catalog = {
            makeOut("win", "mpc", "u1", "Mi Monitor #1", AudioMixer::AudioEndpointKind::DisplaySpeaker, R"(\\?\display#m1)"), // 小写验证大小写不敏感
            makeOut("mac", "Mac", "u2", "Redmi 27U", AudioMixer::AudioEndpointKind::DisplaySpeaker, "CG-M1"),
            makeOut("win", "mpc", "u3", "Mi Monitor #2", AudioMixer::AudioEndpointKind::DisplaySpeaker, R"(\\?\DISPLAY#M2)"),
            makeOut("mac", "Mac", "u4", "Redmi 27U (2)", AudioMixer::AudioEndpointKind::DisplaySpeaker, "CG-M2"),
            makeOut("win", "mpc", "u5", "Side Off", AudioMixer::AudioEndpointKind::DisplaySpeaker, "OFF1"),
            makeOut("mac", "Mac", "u6", "MacBook Pro Speakers", AudioMixer::AudioEndpointKind::BuiltInSpeaker, std::nullopt),
            makeOut("win", "mpc", "u7", "AirPods", AudioMixer::AudioEndpointKind::Headphones, std::nullopt),
        };

        auto const proj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(catalog, topo);
        size_t visibleCount = 0u;
        for (auto const& ep : catalog)
        {
            if (proj.IsEndpointVisible(ep.globalId)) ++visibleCount;
        }
        EXPECT_EQ(visibleCount, 4u);

        // 非活跃共享端点全部隐藏，且共享功放禁静音守卫为 true
        EXPECT_TRUE(!proj.IsEndpointVisible("win::u1"));
        EXPECT_TRUE(proj.IsEndpointInactive("win::u1"));
        EXPECT_TRUE(proj.ShouldBlockDisplayHardwareMute("win::u1"));
        EXPECT_TRUE(!AudioMixer::ShouldAllowLevel2DisplayHardwareMute(
            AudioMixer::AudioEndpointKind::DisplaySpeaker, true, proj.ShouldBlockDisplayHardwareMute("win::u1")));

        // 活跃共享端点可见且统一投影为 monitor.name，且不阻塞本机活跃显示器自身正常控音
        EXPECT_TRUE(proj.IsEndpointVisible("mac::u2"));
        EXPECT_EQ(proj.ProjectedNameFor(catalog[1]), std::string("Mi Monitor (2)"));
        EXPECT_TRUE(!proj.ShouldBlockDisplayHardwareMute("mac::u2"));

        EXPECT_TRUE(proj.IsEndpointVisible("win::u3"));
        EXPECT_EQ(proj.ProjectedNameFor(catalog[2]), std::string("Mi Monitor"));
        EXPECT_TRUE(!proj.ShouldBlockDisplayHardwareMute("win::u3"));
        EXPECT_TRUE(AudioMixer::ShouldAllowLevel2DisplayHardwareMute(
            AudioMixer::AudioEndpointKind::DisplaySpeaker, true, proj.ShouldBlockDisplayHardwareMute("win::u3")));

        EXPECT_TRUE(!proj.IsEndpointVisible("mac::u4"));
        EXPECT_TRUE(proj.ShouldBlockDisplayHardwareMute("mac::u4"));

        // 独立关闭显示器隐藏
        EXPECT_TRUE(!proj.IsEndpointVisible("win::u5"));
        EXPECT_TRUE(proj.IsEndpointInactive("win::u5"));

        // 非 DisplaySpeaker 保持原样可见
        EXPECT_TRUE(proj.IsEndpointVisible("mac::u6"));
        EXPECT_TRUE(proj.IsEndpointVisible("win::u7"));

        // 两台不同活跃物理显示器同名时追加接口后缀
        topo.monitors[0].name = "Redmi G Pro 27U";
        topo.monitors[1].name = "Redmi G Pro 27U";
        auto const dupProj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(catalog, topo);
        EXPECT_EQ(dupProj.ProjectedNameFor(catalog[1]), std::string("Redmi G Pro 27U (HDMI)"));
        EXPECT_EQ(dupProj.ProjectedNameFor(catalog[2]), std::string("Redmi G Pro 27U (DP)"));
    }

    // 45. 10s 热插拔窗口单写者路由承接（非空继承、空路由防误开、10s 超时放弃、焦点迁移）
    void TestMonitorAudioTransfer10sWindow()
    {
        AudioMixer::MonitorAudioTransferManager mgr;
        AudioMixer::DistributedAudioMixerState state{};
        uint64_t seq = 10u;
        auto nextStamp = [&]() {
            return AudioMixer::EntityVersionStamp{ ++seq, "win" };
        };

        auto makeWinDisp = [](std::string uid, std::string physKey) {
            AudioMixer::AudioEndpointDescriptor d{};
            d.globalId = AudioMixer::MakeDeviceGlobalId("win", uid);
            d.hostId = "win";
            d.hostShortName = "mpc";
            d.platformUid = std::move(uid);
            d.displayName = "Mi Monitor";
            d.isInput = false;
            d.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
            d.physicalDisplayKey = std::move(physKey);
            d.isOnline = true;
            return d;
        };

        // 1. 非空路由 + 焦点在 10s 内热插拔上线 -> 精确继承路由、产出 0x43 变更并迁移焦点
        mgr.Register("grp:m1", R"(win|\\?\DISPLAY#M1)", { "mac", "win" }, /*wasFocused=*/true, /*nowMs=*/1000u);
        EXPECT_TRUE(mgr.HasPendingForEndpointKey(R"(win|\\?\display#m1)", 5000u));
        auto const res1 = mgr.TryConsumeForCatalog(
            state,
            { makeWinDisp("wasapi-1", R"(\\?\DISPLAY#M1)") },
            "win",
            5000u,
            nextStamp);
        EXPECT_EQ(res1.consumedCount, 1u);
        EXPECT_EQ(res1.mutations.size(), 1u);
        EXPECT_EQ(res1.mutations[0].entityKind, std::string("outputRoute"));
        EXPECT_EQ(res1.mutations[0].entityId, std::string("win::wasapi-1"));
        EXPECT_EQ(*res1.mutations[0].routedHostIds, (std::vector<std::string>{ "mac", "win" }));
        EXPECT_EQ(state.outputRoutes["win::wasapi-1"], (std::vector<std::string>{ "mac", "win" }));
        EXPECT_EQ(res1.newFocusedOutputId, std::optional<std::string>("win::wasapi-1"));
        EXPECT_EQ(mgr.PendingCount(), 0u);

        // 2. 空路由继承：覆盖潜在默认播种，绝不误开音频路由，且不抢占焦点
        state.outputRoutes["win::wasapi-2"] = { "win" }; // 模拟旧播种
        mgr.Register("grp:m2", R"(win|\\?\DISPLAY#M2)", {}, /*wasFocused=*/false, /*nowMs=*/2000u);
        auto const res2 = mgr.TryConsumeForCatalog(
            state,
            { makeWinDisp("wasapi-2", R"(\\?\DISPLAY#M2)") },
            "win",
            12000u, // 恰好 10000ms 边界内仍有效
            nextStamp);
        EXPECT_EQ(res2.consumedCount, 1u);
        EXPECT_TRUE(state.outputRoutes["win::wasapi-2"].empty());
        EXPECT_TRUE(!res2.newFocusedOutputId.has_value());

        // 3. 超过 10s 窗口自动过期放弃
        mgr.Register("grp:m3", R"(win|\\?\DISPLAY#M3)", { "win" }, /*wasFocused=*/true, /*nowMs=*/3000u);
        EXPECT_TRUE(!mgr.HasPendingForEndpointKey(R"(win|\\?\DISPLAY#M3)", 13001u));
        auto const res3 = mgr.TryConsumeForCatalog(
            state,
            { makeWinDisp("wasapi-3", R"(\\?\DISPLAY#M3)") },
            "win",
            13001u,
            nextStamp);
        EXPECT_EQ(res3.consumedCount, 0u);
        EXPECT_TRUE(res3.mutations.empty());
        EXPECT_TRUE(state.outputRoutes.find("win::wasapi-3") == state.outputRoutes.end());
        EXPECT_EQ(mgr.PendingCount(), 0u);
    }

    // 46. M5 Bug A & B: 两阶段全局分层匹配（显式接口冲突硬拦截 + 无接口提示优先活跃屏 + 零抢占 + 陈旧绑定清理）+ 端到端规范编号稳定
    void TestTwoPhaseDisplaySpeakerBindingAndEndToEndTopologyNaming()
    {
        // 场景 1a: 1 活跃 HDMI (UID4354) + 1 软断开 DP (UID4352)
        //   1a-i: 当端点明确上报 "dp" 时，Phase 1 (activeHdmi) 必须因显式传输冲突拒绝错绑，转而在 Phase 2 精确绑定同接口 inactiveDp
        {
            std::vector<AudioMixer::AudioEndpointDescriptor> outputs;
            AudioMixer::AudioEndpointDescriptor ep{};
            ep.globalId = "win::uid-explicit-dp";
            ep.hostId = "win";
            ep.platformUid = "uid-explicit-dp";
            ep.displayName = "Mi Monitor (NVIDIA High Definition Audio)";
            ep.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
            outputs.push_back(ep);

            std::vector<AudioMixer::OnlineDisplaySpeakerTarget> targets;
            AudioMixer::OnlineDisplaySpeakerTarget inactiveDp{};
            inactiveDp.displayId = "mon-dp-off";
            inactiveDp.friendlyName = "Mi Monitor";
            inactiveDp.supportsDdc = false;
            inactiveDp.hasPhysicalDisplay = true;
            inactiveDp.transportFamily = "dp";
            inactiveDp.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#UID4352)";
            inactiveDp.isInactive = true;
            targets.push_back(inactiveDp);

            AudioMixer::OnlineDisplaySpeakerTarget activeHdmi{};
            activeHdmi.displayId = "mon-hdmi-on";
            activeHdmi.friendlyName = "Mi Monitor";
            activeHdmi.supportsDdc = true;
            activeHdmi.hasPhysicalDisplay = true;
            activeHdmi.transportFamily = "hdmi";
            activeHdmi.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#UID4354)";
            activeHdmi.isInactive = false;
            targets.push_back(activeHdmi);

            std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints;
            hints["uid-explicit-dp"] = AudioMixer::LocalSpeakerHardwareHint{ "", "dp", "Mi Monitor" };

            size_t const bound = AudioMixer::BindDisplaySpeakersInPlace(outputs, targets, hints);
            EXPECT_EQ(bound, 1u);
            EXPECT_EQ(outputs[0].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#UID4352)"));
            EXPECT_EQ(outputs[0].linkedDisplayKey, std::optional<std::string>("mon-dp-off"));
            EXPECT_EQ(outputs[0].gainMode, AudioMixer::OutputGainControlMode::PureSoftwareDigital);
        }

        //   1a-ii: 当端点未上报明确接口（transportFamily == ""）时，Phase 1 优先绑定活跃屏 activeHdmi，软断开屏绝不抢占活跃屏
        {
            std::vector<AudioMixer::AudioEndpointDescriptor> outputs;
            AudioMixer::AudioEndpointDescriptor ep{};
            ep.globalId = "win::uid-unknown-tr";
            ep.hostId = "win";
            ep.platformUid = "uid-unknown-tr";
            ep.displayName = "Mi Monitor (NVIDIA High Definition Audio)";
            ep.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
            outputs.push_back(ep);

            AudioMixer::OnlineDisplaySpeakerTarget inactiveDp{};
            inactiveDp.displayId = "mon-dp-off";
            inactiveDp.friendlyName = "Mi Monitor";
            inactiveDp.supportsDdc = false;
            inactiveDp.hasPhysicalDisplay = true;
            inactiveDp.transportFamily = "dp";
            inactiveDp.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#UID4352)";
            inactiveDp.isInactive = true;

            AudioMixer::OnlineDisplaySpeakerTarget activeHdmi{};
            activeHdmi.displayId = "mon-hdmi-on";
            activeHdmi.friendlyName = "Mi Monitor";
            activeHdmi.supportsDdc = true;
            activeHdmi.hasPhysicalDisplay = true;
            activeHdmi.transportFamily = "hdmi";
            activeHdmi.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#UID4354)";
            activeHdmi.isInactive = false;

            std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints;
            hints["uid-unknown-tr"] = AudioMixer::LocalSpeakerHardwareHint{ "", "", "Mi Monitor" };

            size_t const bound = AudioMixer::BindDisplaySpeakersInPlace(outputs, { inactiveDp, activeHdmi }, hints);
            EXPECT_EQ(bound, 1u);
            EXPECT_EQ(outputs[0].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#UID4354)"));
            EXPECT_EQ(outputs[0].linkedDisplayKey, std::optional<std::string>("mon-hdmi-on"));
            EXPECT_EQ(outputs[0].gainMode, AudioMixer::OutputGainControlMode::DdcHardwareVcp62);
        }

        // 场景 1b: 端点为 hdmi 且携带与软断开 DP 屏碰撞的非配对/基类 ContainerID、活跃 HDMI 屏无 ContainerID -> 精准绑定活跃 UID4354
        {
            for (std::string const& epCid : std::vector<std::string>{
                     "11111111-2222-3333-4444-555555555555",
                     "{00000000-0000-0000-FFFF-FFFFFFFFFFFF}" })
            {
                std::vector<AudioMixer::AudioEndpointDescriptor> outputs;
                AudioMixer::AudioEndpointDescriptor ep{};
                ep.globalId = "win::uid-cid-collide";
                ep.hostId = "win";
                ep.platformUid = "uid-cid-collide";
                ep.displayName = "NVIDIA High Definition Audio";
                ep.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
                outputs.push_back(ep);

                AudioMixer::OnlineDisplaySpeakerTarget inactiveDp{};
                inactiveDp.displayId = "mon-dp-off";
                inactiveDp.friendlyName = "Mi Monitor";
                inactiveDp.hasPhysicalDisplay = true;
                inactiveDp.containerId = epCid;
                inactiveDp.transportFamily = "dp";
                inactiveDp.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#UID4352)";
                inactiveDp.isInactive = true;

                AudioMixer::OnlineDisplaySpeakerTarget activeHdmi{};
                activeHdmi.displayId = "mon-hdmi-on";
                activeHdmi.friendlyName = "Mi Monitor";
                activeHdmi.supportsDdc = true;
                activeHdmi.hasPhysicalDisplay = true;
                activeHdmi.containerId = "";
                activeHdmi.transportFamily = "hdmi";
                activeHdmi.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#UID4354)";
                activeHdmi.isInactive = false;

                std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints;
                hints["uid-cid-collide"] = AudioMixer::LocalSpeakerHardwareHint{
                    epCid, "hdmi", "NVIDIA High Definition Audio"
                };

                size_t const bound = AudioMixer::BindDisplaySpeakersInPlace(outputs, { inactiveDp, activeHdmi }, hints);
                EXPECT_EQ(bound, 1u);
                EXPECT_EQ(outputs[0].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#UID4354)"));
                EXPECT_EQ(outputs[0].linkedDisplayKey, std::optional<std::string>("mon-hdmi-on"));
                EXPECT_EQ(outputs[0].gainMode, AudioMixer::OutputGainControlMode::DdcHardwareVcp62);
            }
        }

        // 场景 2: 2 活跃屏 + 2 端点全局分层不抢占（第 1 端点无 ContainerID，第 2 端点精确 ContainerID 命中第 1 块屏）
        {
            std::vector<AudioMixer::AudioEndpointDescriptor> outputs;
            AudioMixer::AudioEndpointDescriptor epGeneric{};
            epGeneric.globalId = "win::uid-generic";
            epGeneric.hostId = "win";
            epGeneric.platformUid = "uid-generic";
            epGeneric.displayName = "Mi Monitor";
            epGeneric.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
            outputs.push_back(epGeneric);

            AudioMixer::AudioEndpointDescriptor epExactCid{};
            epExactCid.globalId = "win::uid-exact-cid";
            epExactCid.hostId = "win";
            epExactCid.platformUid = "uid-exact-cid";
            epExactCid.displayName = "Mi Monitor";
            epExactCid.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
            outputs.push_back(epExactCid);

            AudioMixer::OnlineDisplaySpeakerTarget t1{};
            t1.displayId = "mon-1";
            t1.friendlyName = "Mi Monitor";
            t1.supportsBleOrAdb = true;
            t1.hasPhysicalDisplay = true;
            t1.containerId = "{AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE}";
            t1.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#DISP_1)";
            t1.isInactive = false;

            AudioMixer::OnlineDisplaySpeakerTarget t2{};
            t2.displayId = "mon-2";
            t2.friendlyName = "Mi Monitor";
            t2.supportsDdc = true;
            t2.hasPhysicalDisplay = true;
            t2.containerId = "";
            t2.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#DISP_2)";
            t2.isInactive = false;

            std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints;
            hints["uid-generic"] = AudioMixer::LocalSpeakerHardwareHint{ "", "", "Mi Monitor" };
            hints["uid-exact-cid"] = AudioMixer::LocalSpeakerHardwareHint{
                "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee", "", "Mi Monitor"
            };

            size_t const bound = AudioMixer::BindDisplaySpeakersInPlace(outputs, { t1, t2 }, hints);
            EXPECT_EQ(bound, 2u);
            // Pass A 先让 outputs[1] 命中 t1，outputs[0] 再拿到 t2，绝不互相抢占
            EXPECT_EQ(outputs[1].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#DISP_1)"));
            EXPECT_EQ(outputs[1].linkedDisplayKey, std::optional<std::string>("mon-1"));
            EXPECT_EQ(outputs[0].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#DISP_2)"));
            EXPECT_EQ(outputs[0].linkedDisplayKey, std::optional<std::string>("mon-2"));
        }

        // 场景 3: 2 WASAPI 端点 + 1 活跃 + 1 软断开 -> 活跃端点绑活跃屏（可见），多余端点在 Phase 2 绑软断开屏（PureSoftwareDigital 且拓扑隐藏）
        {
            std::vector<AudioMixer::AudioEndpointDescriptor> outputs;
            AudioMixer::AudioEndpointDescriptor ep1{};
            ep1.globalId = "win::uid-hdmi";
            ep1.hostId = "win";
            ep1.hostShortName = "mpc";
            ep1.platformUid = "uid-hdmi";
            ep1.displayName = "Mi Monitor";
            ep1.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
            ep1.isOnline = true;
            outputs.push_back(ep1);

            AudioMixer::AudioEndpointDescriptor ep2{};
            ep2.globalId = "win::uid-dp";
            ep2.hostId = "win";
            ep2.hostShortName = "mpc";
            ep2.platformUid = "uid-dp";
            ep2.displayName = "Mi Monitor";
            ep2.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
            ep2.isOnline = true;
            outputs.push_back(ep2);

            AudioMixer::OnlineDisplaySpeakerTarget activeHdmi{};
            activeHdmi.displayId = "mon-hdmi";
            activeHdmi.friendlyName = "Mi Monitor";
            activeHdmi.supportsDdc = true;
            activeHdmi.hasPhysicalDisplay = true;
            activeHdmi.transportFamily = "hdmi";
            activeHdmi.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#UID4354)";
            activeHdmi.isInactive = false;

            AudioMixer::OnlineDisplaySpeakerTarget softDp{};
            softDp.displayId = "mon-dp";
            softDp.friendlyName = "Mi Monitor";
            softDp.supportsBleOrAdb = true;
            softDp.hasPhysicalDisplay = true;
            softDp.transportFamily = "dp";
            softDp.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#UID4352)";
            softDp.isInactive = true;

            std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints;
            hints["uid-hdmi"] = AudioMixer::LocalSpeakerHardwareHint{ "", "hdmi", "Mi Monitor" };
            hints["uid-dp"] = AudioMixer::LocalSpeakerHardwareHint{ "", "dp", "Mi Monitor" };

            size_t const bound = AudioMixer::BindDisplaySpeakersInPlace(outputs, { activeHdmi, softDp }, hints);
            EXPECT_EQ(bound, 2u);
            EXPECT_EQ(outputs[0].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#UID4354)"));
            EXPECT_EQ(outputs[0].gainMode, AudioMixer::OutputGainControlMode::DdcHardwareVcp62);
            EXPECT_EQ(outputs[1].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#UID4352)"));
            EXPECT_EQ(outputs[1].gainMode, AudioMixer::OutputGainControlMode::PureSoftwareDigital);

            // 配合拓扑验证可见性：UID4354 活跃可见，UID4352 软断开隐藏
            PhysicalTopology::ResolvedPhysicalTopology topo{};
            PhysicalTopology::ResolvedPhysicalMonitor monOn{};
            monOn.stableKey = "ep:win|UID4354";
            monOn.name = "Mi Monitor (1)";
            monOn.merged = false;
            monOn.off = false;
            monOn.endpointKeys = { R"(win|\\?\DISPLAY#XMI27B3#UID4354)" };
            topo.monitors.push_back(monOn);

            PhysicalTopology::ResolvedPhysicalMonitor monOff{};
            monOff.stableKey = "ep:win|UID4352";
            monOff.name = "Mi Monitor (2)";
            monOff.merged = false;
            monOff.off = true;
            monOff.endpointKeys = { R"(win|\\?\DISPLAY#XMI27B3#UID4352)" };
            topo.monitors.push_back(monOff);

            auto const proj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(outputs, topo);
            EXPECT_TRUE(proj.IsEndpointVisible("win::uid-hdmi"));
            EXPECT_TRUE(!proj.IsEndpointVisible("win::uid-dp"));
            EXPECT_TRUE(proj.IsEndpointInactive("win::uid-dp"));
        }

        // 场景 4: 陈旧 physicalDisplayKey / linkedDisplayKey 清理（残留指向软断开屏 -> 重绑定刷新为活跃屏）
        {
            std::vector<AudioMixer::AudioEndpointDescriptor> outputs;
            AudioMixer::AudioEndpointDescriptor ep{};
            ep.globalId = "win::uid-stale";
            ep.hostId = "win";
            ep.platformUid = "uid-stale";
            ep.displayName = "Mi Monitor";
            ep.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
            ep.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#UID4352)";
            ep.linkedDisplayKey = "stale-off-mon";
            outputs.push_back(ep);

            AudioMixer::OnlineDisplaySpeakerTarget activeHdmi{};
            activeHdmi.displayId = "mon-active";
            activeHdmi.friendlyName = "Mi Monitor";
            activeHdmi.supportsDdc = true;
            activeHdmi.hasPhysicalDisplay = true;
            activeHdmi.transportFamily = "hdmi";
            activeHdmi.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#UID4354)";
            activeHdmi.isInactive = false;

            AudioMixer::OnlineDisplaySpeakerTarget softDp{};
            softDp.displayId = "stale-off-mon";
            softDp.friendlyName = "Mi Monitor";
            softDp.hasPhysicalDisplay = true;
            softDp.transportFamily = "dp";
            softDp.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#UID4352)";
            softDp.isInactive = true;

            size_t const bound = AudioMixer::BindDisplaySpeakersInPlace(outputs, { softDp, activeHdmi });
            EXPECT_EQ(bound, 1u);
            EXPECT_EQ(outputs[0].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#UID4354)"));
            EXPECT_EQ(outputs[0].linkedDisplayKey, std::optional<std::string>("mon-active"));
            EXPECT_EQ(outputs[0].gainMode, AudioMixer::OutputGainControlMode::DdcHardwareVcp62);
        }

        // 场景 5: 端到端 ResolvePhysicalTopology + ResolvePhysicalTopologyAudioVisibility（双 XMI27B3 切源零漂移）
        {
            auto makePeerDesc = [](std::string key, std::string name, std::string transport, bool isActive, bool portrait) {
                PeerProtocol::PeerDisplayDescriptor d{};
                d.displayKey = std::move(key);
                d.name = std::move(name);
                d.pnpId = "XMI27B3";
                d.manufactureYear = 2024;
                d.manufactureWeek = 12;
                d.transportFamily = std::move(transport);
                d.pixelWidth = portrait ? 2160 : 3840;
                d.pixelHeight = portrait ? 3840 : 2160;
                d.orientedWidthMm = portrait ? 336.0 : 597.0;
                d.orientedHeightMm = portrait ? 597.0 : 336.0;
                d.rotationDegrees = portrait ? 90 : 0;
                d.isActive = isActive;
                d.isBuiltin = false;
                return d;
            };

            auto runTopologyProjection = [&](bool grp1MacActive, bool grp2WinActive) {
                PeerProtocol::PeerHostTopology winTopo{};
                winTopo.hostId = "win-mpc";
                winTopo.hostName = "mpc";
                winTopo.os = "windows";
                winTopo.displays = {
                    makePeerDesc(R"(\\?\DISPLAY#XMI27B3#UID4352)", "Mi Monitor", "dp", !grp1MacActive, false),
                    makePeerDesc(R"(\\?\DISPLAY#XMI27B3#UID4354)", "Mi Monitor", "hdmi", grp2WinActive, true),
                };

                PeerProtocol::PeerHostTopology macTopo{};
                macTopo.hostId = "mac-mbp";
                macTopo.hostName = "Mac";
                macTopo.os = "macos";
                macTopo.displays = {
                    makePeerDesc("CG-LAND", "Mi Monitor (2)", "dp", grp1MacActive, false),
                    makePeerDesc("CG-PORT", "Mi Monitor (1)", "hdmi", !grp2WinActive, true),
                };

                PeerProtocol::PhysicalTopologyConfig cfg{};
                cfg.revision = 1u;
                PeerProtocol::PhysicalMergedGroup g1{};
                g1.groupId = "grp-193027ed";
                g1.endpointKeys = { R"(win-mpc|\\?\DISPLAY#XMI27B3#UID4352)", "mac-mbp|CG-LAND" };
                PeerProtocol::PhysicalMergedGroup g2{};
                g2.groupId = "grp-38886189";
                g2.endpointKeys = { R"(win-mpc|\\?\DISPLAY#XMI27B3#UID4354)", "mac-mbp|CG-PORT" };
                cfg.mergedGroups = { g1, g2 };

                auto const resolved = PhysicalTopology::ResolvePhysicalTopology(
                    winTopo, macTopo, "win-mpc", "mpc", "mac-mbp", "Mac", "macos", true, cfg, "windows");

                auto makeSpeaker = [](std::string host, std::string shortName, std::string uid,
                                      std::string dispName, std::string physKey) {
                    AudioMixer::AudioEndpointDescriptor d{};
                    d.globalId = AudioMixer::MakeDeviceGlobalId(host, uid);
                    d.hostId = std::move(host);
                    d.hostShortName = std::move(shortName);
                    d.platformUid = std::move(uid);
                    d.displayName = std::move(dispName);
                    d.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
                    d.physicalDisplayKey = std::move(physKey);
                    d.isOnline = true;
                    return d;
                };

                std::vector<AudioMixer::AudioEndpointDescriptor> catalog = {
                    makeSpeaker("win-mpc", "mpc", "win-u1", "Mi Monitor", R"(\\?\DISPLAY#XMI27B3#UID4352)"),
                    makeSpeaker("mac-mbp", "Mac", "mac-u1", "Mi Monitor (2)", "CG-LAND"),
                    makeSpeaker("win-mpc", "mpc", "win-u2", "Mi Monitor", R"(\\?\DISPLAY#XMI27B3#UID4354)"),
                    makeSpeaker("mac-mbp", "Mac", "mac-u2", "Mi Monitor (1)", "CG-PORT"),
                };

                auto const proj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(catalog, resolved);
                return std::make_tuple(resolved, catalog, proj);
            };

            // 初始态：grp-193027ed (横屏) Mac 活跃 -> Mi Monitor (1) · Mac；grp-38886189 (竖屏) Win 活跃 -> Mi Monitor (2) · mpc
            {
                auto [resolved, catalog, proj] = runTopologyProjection(/*grp1MacActive=*/true, /*grp2WinActive=*/true);
                EXPECT_EQ(resolved.monitors.size(), 2u);
                EXPECT_EQ(resolved.monitors[0].stableKey, std::string("grp:grp-193027ed"));
                EXPECT_EQ(resolved.monitors[0].name, std::string("Mi Monitor (1)"));
                EXPECT_EQ(resolved.monitors[1].stableKey, std::string("grp:grp-38886189"));
                EXPECT_EQ(resolved.monitors[1].name, std::string("Mi Monitor (2)"));

                EXPECT_TRUE(!proj.IsEndpointVisible("win-mpc::win-u1"));
                EXPECT_TRUE(proj.IsEndpointVisible("mac-mbp::mac-u1"));
                EXPECT_EQ(proj.ProjectedNameFor(catalog[1]), std::string("Mi Monitor (1)"));

                EXPECT_TRUE(proj.IsEndpointVisible("win-mpc::win-u2"));
                EXPECT_EQ(proj.ProjectedNameFor(catalog[2]), std::string("Mi Monitor (2)"));
                EXPECT_TRUE(!proj.IsEndpointVisible("mac-mbp::mac-u2"));
            }

            // 切源翻转后：grp-193027ed 切到 Win 活跃、grp-38886189 切到 Mac 活跃 -> 编号保持 (1)/(2) 零漂移，归属立即反转
            {
                auto [resolved, catalog, proj] = runTopologyProjection(/*grp1MacActive=*/false, /*grp2WinActive=*/false);
                EXPECT_EQ(resolved.monitors.size(), 2u);
                EXPECT_EQ(resolved.monitors[0].stableKey, std::string("grp:grp-193027ed"));
                EXPECT_EQ(resolved.monitors[0].name, std::string("Mi Monitor (1)"));
                EXPECT_EQ(resolved.monitors[1].stableKey, std::string("grp:grp-38886189"));
                EXPECT_EQ(resolved.monitors[1].name, std::string("Mi Monitor (2)"));

                EXPECT_TRUE(proj.IsEndpointVisible("win-mpc::win-u1"));
                EXPECT_EQ(proj.ProjectedNameFor(catalog[0]), std::string("Mi Monitor (1)"));
                EXPECT_TRUE(!proj.IsEndpointVisible("mac-mbp::mac-u1"));

                EXPECT_TRUE(!proj.IsEndpointVisible("win-mpc::win-u2"));
                EXPECT_TRUE(proj.IsEndpointVisible("mac-mbp::mac-u2"));
                EXPECT_EQ(proj.ProjectedNameFor(catalog[3]), std::string("Mi Monitor (2)"));
            }
        }
    }

    void TestAudioStreamSubscriptionMaxActiveHwLatencyCompat()
    {
        // 1. 旧端 JSON 不含 maxActiveHwLatencyUs：解析成功且默认为 0
        {
            std::string const legacyJson =
                R"({"subscriberHostId":"mac-1","wantSystemAudio":true,"wantActiveMic":false,"targetUdpPort":49530})";
            auto parsed = AudioMixer::ParseAudioStreamSubscription(legacyJson);
            EXPECT_TRUE(parsed.has_value());
            EXPECT_EQ(parsed->subscriberHostId, std::string("mac-1"));
            EXPECT_EQ(parsed->wantSystemAudio, true);
            EXPECT_EQ(parsed->wantActiveMic, false);
            EXPECT_EQ(parsed->targetUdpPort, 49530u);
            EXPECT_EQ(parsed->maxActiveHwLatencyUs, 0u);
        }

        // 2. maxActiveHwLatencyUs 为 null 时向后兼容默认为 0
        {
            std::string const nullJson =
                R"({"subscriberHostId":"mac-1","wantSystemAudio":true,"wantActiveMic":false,"targetUdpPort":49530,"maxActiveHwLatencyUs":null})";
            auto parsed = AudioMixer::ParseAudioStreamSubscription(nullJson);
            EXPECT_TRUE(parsed.has_value());
            EXPECT_EQ(parsed->maxActiveHwLatencyUs, 0u);
        }

        // 3. 序列化 maxActiveHwLatencyUs == 0 不崩溃且反序列化回 0
        {
            AudioMixer::AudioStreamSubscriptionPacket pkt{};
            pkt.subscriberHostId = "win-1";
            pkt.wantSystemAudio = true;
            pkt.wantActiveMic = false;
            pkt.targetUdpPort = 49530u;
            pkt.maxActiveHwLatencyUs = 0u;
            std::string const json = AudioMixer::SerializeAudioStreamSubscription(pkt);
            EXPECT_TRUE(json.find("maxActiveHwLatencyUs") == std::string::npos);
            auto parsed = AudioMixer::ParseAudioStreamSubscription(json);
            EXPECT_TRUE(parsed.has_value());
            EXPECT_EQ(*parsed, pkt);
        }

        // 4. 序列化 maxActiveHwLatencyUs == 215000 精确往返
        {
            AudioMixer::AudioStreamSubscriptionPacket pkt{};
            pkt.subscriberHostId = "win-bt";
            pkt.wantSystemAudio = true;
            pkt.wantActiveMic = true;
            pkt.targetUdpPort = 49531u;
            pkt.maxActiveHwLatencyUs = 215000u;
            std::string const json = AudioMixer::SerializeAudioStreamSubscription(pkt);
            auto parsed = AudioMixer::ParseAudioStreamSubscription(json);
            EXPECT_TRUE(parsed.has_value());
            EXPECT_EQ(*parsed, pkt);
            EXPECT_EQ(parsed->maxActiveHwLatencyUs, 215000u);
        }

        // 5. 负值与极大值安全 clamp 不溢出不崩溃
        {
            std::string const negJson =
                R"({"subscriberHostId":"mac-neg","wantSystemAudio":true,"wantActiveMic":false,"targetUdpPort":49530,"maxActiveHwLatencyUs":-12345})";
            auto parsedNeg = AudioMixer::ParseAudioStreamSubscription(negJson);
            EXPECT_TRUE(parsedNeg.has_value());
            EXPECT_EQ(parsedNeg->maxActiveHwLatencyUs, 0u);

            std::string const hugeIntJson =
                R"({"subscriberHostId":"mac-huge","wantSystemAudio":true,"wantActiveMic":false,"targetUdpPort":49530,"maxActiveHwLatencyUs":999999999999})";
            auto parsedHuge = AudioMixer::ParseAudioStreamSubscription(hugeIntJson);
            EXPECT_TRUE(parsedHuge.has_value());
            EXPECT_EQ(parsedHuge->maxActiveHwLatencyUs, 350000u);

            std::string const hugeDoubleJson =
                R"({"subscriberHostId":"mac-dbl","wantSystemAudio":true,"wantActiveMic":false,"targetUdpPort":49530,"maxActiveHwLatencyUs":1e20})";
            auto parsedDbl = AudioMixer::ParseAudioStreamSubscription(hugeDoubleJson);
            EXPECT_TRUE(parsedDbl.has_value());
            EXPECT_EQ(parsedDbl->maxActiveHwLatencyUs, 350000u);
        }
    }

    void TestDynamicRemoteSyncGroupBudgetAndQuantize()
    {
        // Solo / 无远端均返回 0
        EXPECT_EQ(AudioMixer::ComputeRemoteSyncGroupBudgetUs(true, 1u, true, 215000u), 0u);
        EXPECT_EQ(AudioMixer::ComputeRemoteSyncGroupBudgetUs(true, 0u, false, 215000u), 0u);
        EXPECT_EQ(AudioMixer::ComputeRemoteSyncGroupBudgetUs(false, 2u, true, 215000u), 0u);
        EXPECT_EQ(AudioMixer::ComputeRemoteSyncGroupBudgetUs(false, 3u, false, 215000u), 0u);

        // 默认基线（对端未上报或为 0）
        EXPECT_EQ(AudioMixer::ComputeRemoteSyncGroupBudgetUs(true, 2u, true, 0u), 55000u);
        EXPECT_EQ(AudioMixer::ComputeRemoteSyncGroupBudgetUs(true, 2u, false, 0u), 75000u);

        // 有线 + Mac 扬声器（25ms + 35ms = 60ms）
        EXPECT_EQ(AudioMixer::ComputeRemoteSyncGroupBudgetUs(true, 2u, true, 25000u), 60000u);
        // 有线 + 低延迟设备（10ms + 35ms = 45ms < 55ms -> 维持 55ms 下限）
        EXPECT_EQ(AudioMixer::ComputeRemoteSyncGroupBudgetUs(true, 2u, true, 10000u), 55000u);

        // 有线/Wi-Fi + 蓝牙耳机（215ms）
        EXPECT_EQ(AudioMixer::ComputeRemoteSyncGroupBudgetUs(true, 2u, true, 215000u), 250000u);
        EXPECT_EQ(AudioMixer::ComputeRemoteSyncGroupBudgetUs(true, 2u, false, 215000u), 265000u);

        // 极大值溢出保护（严禁 uint32 回绕）
        EXPECT_EQ(AudioMixer::ComputeRemoteSyncGroupBudgetUs(true, 2u, true, UINT32_MAX), 350000u);
        EXPECT_EQ(AudioMixer::ComputeRemoteSyncGroupBudgetUs(true, 2u, false, UINT32_MAX), 350000u);

        // 5ms 向上量化 + 350ms 上限保护
        EXPECT_EQ(AudioMixer::QuantizeHwLatencyUs(0u), 0u);
        EXPECT_EQ(AudioMixer::QuantizeHwLatencyUs(1u), 5000u);
        EXPECT_EQ(AudioMixer::QuantizeHwLatencyUs(5000u), 5000u);
        EXPECT_EQ(AudioMixer::QuantizeHwLatencyUs(19200u), 20000u);
        EXPECT_EQ(AudioMixer::QuantizeHwLatencyUs(214800u), 215000u);
        EXPECT_EQ(AudioMixer::QuantizeHwLatencyUs(500000u), 350000u);
        EXPECT_EQ(AudioMixer::QuantizeHwLatencyUs(UINT32_MAX), 350000u);
    }

    void TestBuildSignedMediaProbeFrameRoundTripAndNonM2Open()
    {
        std::array<uint8_t, 32> pubKey{};
        EXPECT_EQ(md_media_public_key(pubKey.data()), 0);
        std::string const pubHex = PeerProtocol::BytesToHex(pubKey.data(), pubKey.size());
        EXPECT_EQ(pubHex.size(), 64u);

        std::array<uint8_t, 16> const saltA = {
            0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
            0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f
        };
        std::array<uint8_t, 16> const saltB = {
            0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
            0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f
        };

        std::unique_ptr<MdMediaSession, decltype(&md_media_destroy)> sessA(
            md_media_create(
                saltA.data(),
                saltB.data(),
                reinterpret_cast<uint8_t const*>(pubHex.data()),
                pubHex.size()),
            md_media_destroy);
        std::unique_ptr<MdMediaSession, decltype(&md_media_destroy)> sessB(
            md_media_create(
                saltB.data(),
                saltA.data(),
                reinterpret_cast<uint8_t const*>(pubHex.data()),
                pubHex.size()),
            md_media_destroy);
        EXPECT_TRUE(sessA != nullptr);
        EXPECT_TRUE(sessB != nullptr);

        // 非法参数拒收检查
        std::array<uint8_t, 100> badFrame{};
        EXPECT_TRUE(!AudioMixer::AudioMixerEngine::BuildSignedMediaProbeFrame(
            nullptr, "win-host-a", 0x11223344u, 1u, badFrame));
        EXPECT_TRUE(!AudioMixer::AudioMixerEngine::BuildSignedMediaProbeFrame(
            sessA.get(), "win-host-a", 0u, 1u, badFrame));
        EXPECT_TRUE(!AudioMixer::AudioMixerEngine::BuildSignedMediaProbeFrame(
            sessA.get(), "win-host-a", 0x11223344u, 4u, badFrame));

        // 1. M2 往返：A 构建探针 -> B md_media_receive 返回 2 并产生 100B 回包 -> A 吸收回包返回 0
        std::string const hostA = "win-host-a";
        std::string const hostB = "3F2B8C1E-5A7D-4E90-9B3C-6D1F0A2E4B58";
        std::string const canonA = MiDisplay::Synergy::CanonicalizeHostId(hostA);
        std::string const canonB = MiDisplay::Synergy::CanonicalizeHostId(hostB);
        std::unique_ptr<MdMediaClock, decltype(&md_media_clock_destroy)> clockA(
            md_media_clock_create(reinterpret_cast<uint8_t const*>(canonA.data()), 0x11223344u, 1u),
            md_media_clock_destroy);
        std::unique_ptr<MdMediaClock, decltype(&md_media_clock_destroy)> clockB(
            md_media_clock_create(reinterpret_cast<uint8_t const*>(canonB.data()), 0x55667788u, 0u),
            md_media_clock_destroy);
        EXPECT_TRUE(clockA != nullptr);
        EXPECT_TRUE(clockB != nullptr);

        std::array<uint8_t, 100> probe1{};
        EXPECT_TRUE(AudioMixer::AudioMixerEngine::BuildSignedMediaProbeFrame(
            sessA.get(), hostA, 0x11223344u, 1u, probe1));
        EXPECT_EQ(probe1[0], static_cast<uint8_t>('M'));
        EXPECT_EQ(probe1[1], static_cast<uint8_t>('D'));
        EXPECT_EQ(probe1[2], static_cast<uint8_t>('A'));
        EXPECT_EQ(probe1[3], static_cast<uint8_t>('2'));
        EXPECT_EQ(probe1[5], 0xfeu);

        std::array<uint8_t, 100> response{};
        int32_t const rxStatusB = md_media_receive(
            clockB.get(),
            sessB.get(),
            probe1.data(),
            probe1.size(),
            1000000LL,
            response.data());
        EXPECT_EQ(rxStatusB, 2);
        EXPECT_EQ(response[0], static_cast<uint8_t>('M'));
        EXPECT_EQ(response[1], static_cast<uint8_t>('D'));
        EXPECT_EQ(response[2], static_cast<uint8_t>('A'));
        EXPECT_EQ(response[3], static_cast<uint8_t>('2'));
        EXPECT_EQ(response[5], 0xfeu);

        std::array<uint8_t, 100> unusedResp{};
        int32_t const rxStatusA = md_media_receive(
            clockA.get(),
            sessA.get(),
            response.data(),
            response.size(),
            1002000LL,
            unusedResp.data());
        EXPECT_EQ(rxStatusA, 0);

        // 2. 非 M2 路径：打开另一枚探针，md_media_packet 返回 0 且 pkt[5] == 0xfe
        std::array<uint8_t, 100> probe2{};
        EXPECT_TRUE(AudioMixer::AudioMixerEngine::BuildSignedMediaProbeFrame(
            sessA.get(), hostB, 0x11223344u, 1u, probe2));
        int32_t const openRc = md_media_packet(sessB.get(), probe2.data(), probe2.size(), 0u);
        EXPECT_EQ(openRc, 0);
        EXPECT_EQ(probe2[5], 0xfeu);
    }

    // 49. 主机音源永久无静音化与向后兼容归一化（NormalizeHostSourceState / SetHostVolume / ToggleHostMute / 0x43 / 0x42）
    void TestHostNoMuteNormalizationAndCompat()
    {
        // 1. NormalizeHostSourceState 边界矩阵：0/75/true -> 75/false, 0/0/true -> 60/false, 45/80/true -> 45/false
        {
            AudioMixer::VolumeMuteState s1{ 0, 75, true, { 1, "win" } };
            AudioMixer::NormalizeHostSourceState(s1);
            EXPECT_EQ(s1.volume, 75);
            EXPECT_EQ(s1.preMuteVolume, 75);
            EXPECT_TRUE(!s1.muted);

            AudioMixer::VolumeMuteState s2{ 0, 0, true, { 1, "win" } };
            AudioMixer::NormalizeHostSourceState(s2);
            EXPECT_EQ(s2.volume, AudioMixer::kDefaultHostRestoreVolume);
            EXPECT_EQ(s2.preMuteVolume, AudioMixer::kDefaultHostRestoreVolume);
            EXPECT_TRUE(!s2.muted);

            AudioMixer::VolumeMuteState s3{ -5, 120, true, { 1, "win" } };
            AudioMixer::NormalizeHostSourceState(s3);
            EXPECT_EQ(s3.volume, 100);
            EXPECT_EQ(s3.preMuteVolume, 100);
            EXPECT_TRUE(!s3.muted);

            AudioMixer::VolumeMuteState s4{ 45, 80, true, { 1, "win" } };
            AudioMixer::NormalizeHostSourceState(s4);
            EXPECT_EQ(s4.volume, 45);
            EXPECT_EQ(s4.preMuteVolume, 45);
            EXPECT_TRUE(!s4.muted);
        }

        // 2. ToggleHostMute 与 SetHostVolume(..., 0) 永不将主机置为静音且音量下限为 1
        AudioMixer::DistributedAudioMixerState st{};
        auto const& initToggle = AudioMixer::StateReducer::ToggleHostMute(st, "mpc", { 1, "win" });
        EXPECT_TRUE(!initToggle.muted);
        EXPECT_EQ(initToggle.volume, AudioMixer::kDefaultHostRestoreVolume);
        EXPECT_EQ(initToggle.preMuteVolume, AudioMixer::kDefaultHostRestoreVolume);

        auto const& afterZero = AudioMixer::StateReducer::SetHostVolume(st, "mpc", 0, { 2, "win" });
        EXPECT_TRUE(!afterZero.muted);
        EXPECT_EQ(afterZero.volume, 1);
        EXPECT_EQ(afterZero.preMuteVolume, 1);

        auto const& afterNeg = AudioMixer::StateReducer::SetHostVolume(st, "mpc", -10, { 3, "win" });
        EXPECT_TRUE(!afterNeg.muted);
        EXPECT_EQ(afterNeg.volume, 1);

        auto const& afterHigh = AudioMixer::StateReducer::SetHostVolume(st, "mpc", 150, { 4, "win" });
        EXPECT_TRUE(!afterHigh.muted);
        EXPECT_EQ(afterHigh.volume, 100);

        // 再次 ToggleHostMute 绝不静音
        auto const& secondToggle = AudioMixer::StateReducer::ToggleHostMute(st, "mpc", { 5, "win" });
        EXPECT_TRUE(!secondToggle.muted);
        EXPECT_EQ(secondToggle.volume, 100);

        // 3. ApplyTileMutation("host", muted=true, volume=0) 自动归一化
        AudioMixer::AudioTileMutationPacket hostMut{};
        hostMut.entityKind = "host";
        hostMut.entityId = "mac";
        hostMut.volume = 0;
        hostMut.preMuteVolume = 75;
        hostMut.muted = true;
        hostMut.lamportSeq = 10;
        hostMut.writerHostId = "mac";
        EXPECT_TRUE(AudioMixer::StateReducer::ApplyTileMutation(st, hostMut));
        EXPECT_TRUE(!st.hostSources["mac"].muted);
        EXPECT_EQ(st.hostSources["mac"].volume, 75);
        EXPECT_EQ(st.hostSources["mac"].preMuteVolume, 75);

        // 异常本地 muted=true 遇旧版 stamp 乱序到达时也顺手归一化（且 LWW 仍拒绝覆写高 stamp）
        st.hostSources["mac"] = { 0, 0, true, { 20, "mac" } };
        AudioMixer::AudioTileMutationPacket staleHostMut = hostMut;
        staleHostMut.lamportSeq = 15;
        EXPECT_TRUE(!AudioMixer::StateReducer::ApplyTileMutation(st, staleHostMut));
        EXPECT_TRUE(!st.hostSources["mac"].muted);
        EXPECT_EQ(st.hostSources["mac"].volume, AudioMixer::kDefaultHostRestoreVolume);
        EXPECT_EQ(st.hostSources["mac"].stamp.lamportSeq, 20u);

        // 4. MergeFullState 与 MergeRemoteState 对带 muted=true 的 hostStates 自动归一化
        AudioMixer::AudioMixerStateSyncPacket syncPkt{};
        syncPkt.stateEpoch = 30;
        syncPkt.writerHostId = "mac";
        syncPkt.hasExplicitOutputRoutes = true;
        syncPkt.hostStates["mac"] = { 0, 82, true, { 30, "mac" } };
        syncPkt.hostStates["mpc"] = { 0, 0, true, { 30, "mac" } };
        AudioMixer::StateReducer::MergeFullState(st, syncPkt);
        EXPECT_TRUE(!st.hostSources["mac"].muted);
        EXPECT_EQ(st.hostSources["mac"].volume, 82);
        EXPECT_TRUE(!st.hostSources["mpc"].muted);
        EXPECT_EQ(st.hostSources["mpc"].volume, AudioMixer::kDefaultHostRestoreVolume);
    }

    // 50. 连接输出路由自动解除输出静音态 + 耳机断连防社死与物理静音键/麦克风静音零退化
    void TestUnmuteOutputOnRouteConnectAndPreservedGuards()
    {
        AudioMixer::AudioEndpointDescriptor spk{};
        spk.globalId = "win::spk";
        spk.hostId = "win";
        spk.isInput = false;
        spk.kind = AudioMixer::AudioEndpointKind::BuiltInSpeaker;
        spk.isOnline = true;

        AudioMixer::AudioEndpointDescriptor hp{};
        hp.globalId = "win::airpods";
        hp.hostId = "win";
        hp.isInput = false;
        hp.kind = AudioMixer::AudioEndpointKind::Headphones;
        hp.isOnline = true;

        AudioMixer::AudioEndpointDescriptor mic{};
        mic.globalId = "win::mic";
        mic.hostId = "win";
        mic.isInput = true;
        mic.kind = AudioMixer::AudioEndpointKind::ExternalMic;
        mic.isOnline = true;

        std::vector<AudioMixer::AudioEndpointDescriptor> catalog = { spk, hp, mic };
        std::vector<std::string> const onlineHosts = { "win", "mac" };

        AudioMixer::DistributedAudioMixerState st{};
        st.hostSources["win"] = { 100, 100, false, { 1, "win" } };
        st.hostSources["mac"] = { 90, 90, false, { 1, "mac" } };
        st.outputDevices[spk.globalId] = { 55, 55, false, { 1, "win" } };
        st.outputDevices[hp.globalId] = { 42, 42, false, { 1, "win" } };
        st.outputRoutes[spk.globalId] = { "win" };
        st.outputRoutes[hp.globalId] = { "win" };
        st.micStates[mic.globalId] = { 75, 75, false, { 1, "win" } };

        // 1. 物理键盘静音键（ApplyGlobalVolumeStep "mute"）将活跃输出置为静音
        int const mutedCount = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            st, catalog, onlineHosts, "mute", 0, { 2, "win" });
        EXPECT_EQ(mutedCount, 2);
        EXPECT_TRUE(st.outputDevices[spk.globalId].muted);
        EXPECT_TRUE(st.outputDevices[hp.globalId].muted);

        // 2. 新增连接路由时自动解除输出静音并恢复非零音量
        auto const nextHosts = AudioMixer::StateReducer::ToggleOutputHostRoute(
            st, spk.globalId, "mac", { 3, "win" });
        EXPECT_EQ(nextHosts, (std::vector<std::string>{ "mac", "win" }));
        auto unmutedSpk = AudioMixer::StateReducer::UnmuteOutputOnRouteConnectIfNeeded(
            st, catalog, spk.globalId, { 4, "win" });
        EXPECT_TRUE(unmutedSpk.has_value());
        EXPECT_TRUE(!unmutedSpk->muted);
        EXPECT_EQ(unmutedSpk->volume, 55);
        EXPECT_TRUE(!st.outputDevices[spk.globalId].muted);
        EXPECT_EQ(st.outputDevices[spk.globalId].volume, 55);

        // 已处于非静音态的输出再次调用返回 std::nullopt
        auto noopAgain = AudioMixer::StateReducer::UnmuteOutputOnRouteConnectIfNeeded(
            st, catalog, spk.globalId, { 5, "win" });
        EXPECT_TRUE(!noopAgain.has_value());

        // 0/0/true 静音输出连接路由时恢复默认输出音量 40%
        st.outputDevices[spk.globalId] = { 0, 0, true, { 6, "win" } };
        auto restoredDefault = AudioMixer::StateReducer::UnmuteOutputOnRouteConnectIfNeeded(
            st, catalog, spk.globalId, { 7, "win" });
        EXPECT_TRUE(restoredDefault.has_value());
        EXPECT_TRUE(!restoredDefault->muted);
        EXPECT_EQ(restoredDefault->volume, AudioMixer::kDefaultOutputRestoreVolume);

        // 3. 耳机断连（isSuspendedByDisconnect == true）绝不误解除静音
        auto guard = AudioMixer::StateReducer::HandleOutputDisconnected(
            st, catalog, hp.globalId, { 8, "win" }, onlineHosts);
        EXPECT_TRUE(guard.wasPersonalHeadphone);
        EXPECT_TRUE(catalog[1].isSuspendedByDisconnect);
        EXPECT_TRUE(st.outputDevices[hp.globalId].muted);

        auto blockedHp = AudioMixer::StateReducer::UnmuteOutputOnRouteConnectIfNeeded(
            st, catalog, hp.globalId, { 9, "win" });
        EXPECT_TRUE(!blockedHp.has_value());
        EXPECT_TRUE(st.outputDevices[hp.globalId].muted);

        auto blockedHpDirect = AudioMixer::StateReducer::UnmuteOutputOnRouteConnectIfNeeded(
            st, hp.globalId, { 10, "win" }, /*isSuspendedByDisconnect=*/true);
        EXPECT_TRUE(!blockedHpDirect.has_value());
        EXPECT_TRUE(st.outputDevices[hp.globalId].muted);

        // 4. 物理静音键往返（静音 -> 再按恢复）与麦克风静音完好无退化
        int const muteAgain = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            st, catalog, onlineHosts, "mute", 0, { 11, "win" });
        EXPECT_EQ(muteAgain, 1);
        EXPECT_TRUE(st.outputDevices[spk.globalId].muted);

        int const unmuteViaKey = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            st, catalog, onlineHosts, "mute", 0, { 12, "win" });
        EXPECT_EQ(unmuteViaKey, 1);
        EXPECT_TRUE(!st.outputDevices[spk.globalId].muted);
        EXPECT_EQ(st.outputDevices[spk.globalId].volume, AudioMixer::kDefaultOutputRestoreVolume);

        AudioMixer::StateReducer::ToggleMicMute(st, mic.globalId, { 13, "win" });
        EXPECT_TRUE(st.micStates[mic.globalId].muted);
        AudioMixer::StateReducer::ToggleMicMute(st, mic.globalId, { 14, "win" });
        EXPECT_TRUE(!st.micStates[mic.globalId].muted);
        EXPECT_EQ(st.micStates[mic.globalId].volume, 75);
    }

    // 51. M5-1.3/1.4/1.6/1.7：单麦排他 ActivateMicRoute、独立预设音量/静音、全关清空与 0x46 可选 activeMicLevelPermille
    void TestMicSingleSourceRouteActivationAnd0x46Level()
    {
        AudioMixer::MixerState st{};
        AudioMixer::LamportStamp s1{ 1, "win" };
        AudioMixer::LamportStamp s2{ 2, "win" };
        AudioMixer::LamportStamp s3{ 3, "win" };
        AudioMixer::LamportStamp s4{ 4, "win" };
        AudioMixer::LamportStamp s5{ 5, "win" };
        AudioMixer::LamportStamp s6{ 6, "win" };
        AudioMixer::LamportStamp s7{ 7, "win" };

        // 1. 独立预设音量/静音绝不修改 activeMicGlobalId 或 micReceivers
        auto& preset2 = AudioMixer::StateReducer::SetMicPresetVolume(st, "win::mic2", 85, s1);
        EXPECT_EQ(preset2.volume, 85);
        EXPECT_TRUE(!preset2.muted);
        EXPECT_TRUE(!st.activeMicGlobalId.has_value());
        EXPECT_TRUE(st.micReceivers.empty());

        auto& preset2Muted = AudioMixer::StateReducer::ToggleMicPresetMute(st, "win::mic2", s2);
        EXPECT_TRUE(preset2Muted.muted);
        EXPECT_EQ(preset2Muted.preMuteVolume, 85);
        EXPECT_TRUE(!st.activeMicGlobalId.has_value());

        // 2. 激活 mic1 给 mac（未初始化默认 70%/非静音）
        EXPECT_TRUE(AudioMixer::StateReducer::ActivateMicRoute(st, "win::mic1", "mac", s3));
        EXPECT_TRUE(st.activeMicGlobalId.has_value());
        EXPECT_EQ(*st.activeMicGlobalId, "win::mic1");
        EXPECT_EQ(st.micReceivers.size(), 1u);
        EXPECT_TRUE(AudioMixer::ResolveMicReceiveEnabled(st.micReceivers, "mac"));
        EXPECT_TRUE(!AudioMixer::ResolveMicReceiveEnabled(st.micReceivers, "win"));
        EXPECT_EQ(st.micStates["win::mic1"].volume, 70);
        EXPECT_TRUE(!st.micStates["win::mic1"].muted);

        // 3. 在同一 activeMic 下追加开启 win，双主机同时接收
        EXPECT_TRUE(AudioMixer::StateReducer::ActivateMicRoute(st, "win::mic1", "win", s4));
        EXPECT_TRUE(AudioMixer::ResolveMicReceiveEnabled(st.micReceivers, "mac"));
        EXPECT_TRUE(AudioMixer::ResolveMicReceiveEnabled(st.micReceivers, "win"));

        // 4. 切换到不同麦 mic2 给 win：清空其他主机 micReceivers，仅置 win=true，且原样保留 mic2 的预设静音！
        EXPECT_TRUE(AudioMixer::StateReducer::ActivateMicRoute(st, "win::mic2", "win", s5));
        EXPECT_EQ(*st.activeMicGlobalId, "win::mic2");
        EXPECT_EQ(st.micReceivers.size(), 1u);
        EXPECT_TRUE(AudioMixer::ResolveMicReceiveEnabled(st.micReceivers, "win"));
        EXPECT_TRUE(!AudioMixer::ResolveMicReceiveEnabled(st.micReceivers, "mac"));
        EXPECT_TRUE(st.micStates["win::mic2"].muted);
        EXPECT_EQ(st.micStates["win::mic2"].volume, 85);

        // 5. 切回未静音但音量为 0 的 mic3：自动恢复 preMuteVolume > 0 ? preMuteVolume : 70
        st.micStates["win::mic3"] = { 0, 62, false, s4 };
        EXPECT_TRUE(AudioMixer::StateReducer::ActivateMicRoute(st, "win::mic3", "mac", s6));
        EXPECT_EQ(*st.activeMicGlobalId, "win::mic3");
        EXPECT_EQ(st.micStates["win::mic3"].volume, 62);
        EXPECT_TRUE(!st.micStates["win::mic3"].muted);

        // 6. 关闭最后一台接收主机 mac：立即清空 activeMicGlobalId 与 micReceivers
        EXPECT_TRUE(!AudioMixer::StateReducer::ActivateMicRoute(st, "win::mic3", "mac", s7));
        EXPECT_TRUE(!st.activeMicGlobalId.has_value());
        EXPECT_TRUE(st.micReceivers.empty());

        // 7. 0x46 AudioDiagnosticStatsPacket 可选 activeMicLevelPermille 向后兼容编解码
        AudioMixer::AudioDiagnosticStatsPacket legacyDiag{};
        legacyDiag.hostId = "win-host";
        legacyDiag.jitterMs = 2.0;
        std::string const legacyJson = AudioMixer::SerializeAudioDiagnosticStats(legacyDiag);
        EXPECT_TRUE(legacyJson.find("activeMicLevelPermille") == std::string::npos);
        auto parsedLegacy = AudioMixer::ParseAudioDiagnosticStats(legacyJson);
        EXPECT_TRUE(parsedLegacy.has_value());
        EXPECT_TRUE(!parsedLegacy->activeMicLevelPermille.has_value());

        AudioMixer::AudioDiagnosticStatsPacket levelDiag = legacyDiag;
        levelDiag.activeMicLevelPermille = 642u;
        std::string const levelJson = AudioMixer::SerializeAudioDiagnosticStats(levelDiag);
        EXPECT_TRUE(levelJson.find("\"activeMicLevelPermille\":642") != std::string::npos);
        auto parsedLevel = AudioMixer::ParseAudioDiagnosticStats(levelJson);
        EXPECT_TRUE(parsedLevel.has_value());
        EXPECT_TRUE(parsedLevel->activeMicLevelPermille.has_value());
        EXPECT_EQ(*parsedLevel->activeMicLevelPermille, 642u);

        // 越界值钳位到 1000
        auto clampedLevel = AudioMixer::ParseAudioDiagnosticStats(
            R"({"hostId":"mac-host","jitterMs":1.0,"activeMicLevelPermille":2500})");
        EXPECT_TRUE(clampedLevel.has_value());
        EXPECT_TRUE(clampedLevel->activeMicLevelPermille.has_value());
        EXPECT_EQ(*clampedLevel->activeMicLevelPermille, 1000u);
    }

    // 52. M5-1.2：SelfWriteEchoGuard 从静音恢复（transitionFromMuted=true）800ms / ±10% 吞掉中间态 bMuted=TRUE 回声
    void TestSelfWriteEchoGuardTransitionAndBluetoothWindow()
    {
        AudioMixer::SelfWriteEchoGuard guard;

        // 默认 (250ms, ±2%) 保持 100% 兼容
        guard.RecordWrite("wired-spk", 50, false, 1000u);
        EXPECT_TRUE(guard.ShouldSuppressCallback("wired-spk", 52, false, 1200u));
        EXPECT_TRUE(!guard.ShouldSuppressCallback("wired-spk", 53, false, 1200u));
        EXPECT_TRUE(!guard.ShouldSuppressCallback("wired-spk", 50, true, 1200u));
        EXPECT_TRUE(!guard.ShouldSuppressCallback("wired-spk", 50, false, 1251u));

        // 蓝牙/采集端点从静音恢复：800ms / ±10% 宽容窗口内吞掉中间态 bMuted=TRUE 与粗量化回声
        guard.RecordWrite("bt-hfp-mic", 70, false, 2000u, 800u, 10, /*transitionFromMuted=*/true);
        EXPECT_TRUE(guard.ShouldSuppressCallback("bt-hfp-mic", 70, true, 2100u));
        EXPECT_TRUE(guard.ShouldSuppressCallback("bt-hfp-mic", 63, true, 2500u));
        EXPECT_TRUE(guard.ShouldSuppressCallback("bt-hfp-mic", 79, false, 2800u));
        // 超过 ±10% 外部大跳变仍放行
        EXPECT_TRUE(!guard.ShouldSuppressCallback("bt-hfp-mic", 85, false, 2300u));
        EXPECT_TRUE(!guard.ShouldSuppressCallback("bt-hfp-mic", 85, true, 2300u));
        // 超过 800ms 窗口后放行
        EXPECT_TRUE(!guard.ShouldSuppressCallback("bt-hfp-mic", 70, true, 2801u));

        // 6 参数单端点重载同样生效
        AudioMixer::SelfWriteEchoGuard singleGuard;
        singleGuard.RecordWrite(5000u, 60, false, 800u, 10, true);
        EXPECT_TRUE(singleGuard.ShouldSuppressCallback(54, true, 5400u));
        EXPECT_TRUE(singleGuard.ShouldSuppressCallback(68, false, 5800u));
        EXPECT_TRUE(!singleGuard.ShouldSuppressCallback(60, true, 5801u));
    }

    // 53. M5-1.5：BluetoothHeadsetGroupTable 编组、3000ms 保护窗断连抑制、HFP 透明故障转移与停麦切回 A2DP
    void TestBluetoothHeadsetGroupTableHfpFailoverAndRecovery()
    {
        // 1. 名称规范化剥离 Hands-Free AG Audio / Hands-Free / Stereo
        EXPECT_EQ(AudioMixer::NormalizeBluetoothHeadsetBaseName("Headphones (AirPods Pro Stereo)"), "airpods pro");
        EXPECT_EQ(AudioMixer::NormalizeBluetoothHeadsetBaseName("Headset (AirPods Pro Hands-Free AG Audio)"), "airpods pro");
        EXPECT_EQ(AudioMixer::NormalizeBluetoothHeadsetBaseName("Headset Microphone (AirPods Pro Hands-Free)"), "airpods pro");
        EXPECT_EQ(AudioMixer::NormalizeBluetoothHeadsetBaseName("Sony WH-1000XM5 (Hands-Free AG Audio)"), "sony wh-1000xm5");
        EXPECT_EQ(AudioMixer::NormalizeBluetoothHeadsetBaseName("Sony WH-1000XM5 Stereo"), "sony wh-1000xm5");

        AudioMixer::BluetoothHeadsetGroupTable table;

        // 2. 同 ContainerID 主键编组 + 无 ContainerID 规范化蓝牙名兜底 + 非蓝牙板载设备不误编组
        std::vector<AudioMixer::BluetoothHeadsetEndpointInfo> initialEps = {
            { "uid-ap-a2dp", "Headphones (AirPods Pro Stereo)", "{11111111-2222-3333-4444-555555555555}", false, true, AudioMixer::AudioEndpointKind::Headphones },
            { "uid-ap-hfp-out", "Headset (AirPods Pro Hands-Free AG Audio)", "{11111111-2222-3333-4444-555555555555}", false, true, AudioMixer::AudioEndpointKind::Headphones },
            { "uid-ap-hfp-in", "Headset (AirPods Pro Hands-Free AG Audio)", "{11111111-2222-3333-4444-555555555555}", true, true, AudioMixer::AudioEndpointKind::HeadsetMic },
            { "uid-sony-a2dp", "Sony WH-1000XM5 Stereo", "", false, true, AudioMixer::AudioEndpointKind::Headphones },
            { "uid-sony-hfp-out", "Sony WH-1000XM5 Hands-Free AG Audio", "", false, true, AudioMixer::AudioEndpointKind::Headphones },
            { "uid-sony-hfp-in", "Sony WH-1000XM5 Hands-Free", "", true, true, AudioMixer::AudioEndpointKind::HeadsetMic },
            { "uid-realtek-spk", "Speakers (Realtek High Definition Audio)", "{aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee}", false, true, AudioMixer::AudioEndpointKind::BuiltInSpeaker },
            { "uid-realtek-mic", "Microphone Array (Realtek High Definition Audio)", "{aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee}", true, true, AudioMixer::AudioEndpointKind::BuiltInMic },
        };
        table.UpdateCatalog(initialEps, 1000u);

        EXPECT_EQ(table.GroupCount(), 2u);
        EXPECT_TRUE(table.AreInSameGroup("uid-ap-a2dp", "uid-ap-hfp-in"));
        EXPECT_TRUE(table.AreInSameGroup("uid-ap-a2dp", "uid-ap-hfp-out"));
        EXPECT_TRUE(table.AreInSameGroup("uid-sony-a2dp", "uid-sony-hfp-in"));
        EXPECT_TRUE(!table.AreInSameGroup("uid-ap-a2dp", "uid-sony-a2dp"));
        EXPECT_TRUE(!table.AreInSameGroup("uid-realtek-spk", "uid-realtek-mic"));
        EXPECT_TRUE(!table.ShouldSuppressDisconnectOrDegraded("uid-ap-a2dp", 1000u));

        // 3. 开麦激活：激活态抑制同组 A2DP 断连/降级，A2DP 暂不可用时透明故障转移到 hfpRenderUid
        table.NotifyMicCaptureStarted("uid-ap-hfp-in", 2000u);
        EXPECT_TRUE(table.ShouldSuppressDisconnectOrDegraded("uid-ap-a2dp", 2050u));
        EXPECT_TRUE(table.ShouldSuppressDisconnectOrDegraded("uid-ap-a2dp", 8000u)); // 持续采集期间一直受保护

        // 模拟 Windows 切换 HFP 导致 A2DP 离开 DEVICE_STATE_ACTIVE
        table.MarkA2dpTemporarilyUnavailable("uid-ap-a2dp", 2100u);
        auto failover = table.ResolveEffectiveRenderTarget("uid-ap-a2dp", false, 2100u);
        EXPECT_EQ(failover.logicalUid, "uid-ap-a2dp");
        EXPECT_EQ(failover.effectiveWasapiUid, "uid-ap-hfp-out");
        EXPECT_TRUE(failover.isHfpFallback);
        EXPECT_TRUE(!failover.switchedBackToA2dp);

        // 4. 关麦停止采集：3000ms 保护窗继续生效，按 400ms -> 800ms -> 1500ms 退避重检 A2DP，恢复后自动无缝切回 A2DP
        table.NotifyMicCaptureStopped("uid-ap-hfp-in", 10000u);
        EXPECT_TRUE(table.ShouldSuppressDisconnectOrDegraded("uid-ap-a2dp", 12999u));
        EXPECT_TRUE(table.ShouldSuppressDisconnectOrDegraded("uid-ap-a2dp", 13000u));
        EXPECT_TRUE(!table.ShouldSuppressDisconnectOrDegraded("uid-ap-a2dp", 13001u));

        auto delay1 = table.NextA2dpRecheckDelayMs(10000u);
        EXPECT_TRUE(delay1.has_value());
        EXPECT_EQ(*delay1, 400u);
        auto due1 = table.CollectDueA2dpRecheckUids(10400u);
        EXPECT_EQ(due1, (std::vector<std::string>{ "uid-ap-a2dp" }));
        auto delay2 = table.NextA2dpRecheckDelayMs(10400u);
        EXPECT_TRUE(delay2.has_value());
        EXPECT_EQ(*delay2, 400u);
        auto due2 = table.CollectDueA2dpRecheckUids(10800u);
        EXPECT_EQ(due2, (std::vector<std::string>{ "uid-ap-a2dp" }));
        auto delay3 = table.NextA2dpRecheckDelayMs(10800u);
        EXPECT_TRUE(delay3.has_value());
        EXPECT_EQ(*delay3, 800u);
        auto due3 = table.CollectDueA2dpRecheckUids(11600u);
        EXPECT_EQ(due3, (std::vector<std::string>{ "uid-ap-a2dp" }));
        auto delay4 = table.NextA2dpRecheckDelayMs(11600u);
        EXPECT_TRUE(delay4.has_value());
        EXPECT_EQ(*delay4, 1500u);

        // A2DP 恢复 DEVICE_STATE_ACTIVE -> 无缝切回 A2DP
        table.MarkA2dpOnline("uid-ap-a2dp", 11800u);
        auto recovered = table.ResolveEffectiveRenderTarget("uid-ap-a2dp", true, 11800u);
        EXPECT_EQ(recovered.logicalUid, "uid-ap-a2dp");
        EXPECT_EQ(recovered.effectiveWasapiUid, "uid-ap-a2dp");
        EXPECT_TRUE(!recovered.isHfpFallback);
        EXPECT_TRUE(recovered.switchedBackToA2dp);
        EXPECT_TRUE(!table.NextA2dpRecheckDelayMs(11800u).has_value());
    }

    // 54. M5-2.1：Level-3 虚拟声卡职责隔离（双卡/单卡/无卡防串音）、策略 1024 组合不变量与 Config WAL/偏移持久化
    void TestLevel3VirtualBusRoleIsolationPolicyAndWal()
    {
        AudioMixer::VirtualRenderEndpointCandidate vbCable{
            "uid-vbcable", "CABLE Input (VB-Audio Virtual Cable)", "{11111111-1111-1111-1111-111111111111}", "vbcable", 1, 1
        };
        AudioMixer::VirtualRenderEndpointCandidate vbCableDupPin{
            "uid-vbcable-pin2", "CABLE Input Alt (VB-Audio Virtual Cable)", "{11111111-1111-1111-1111-111111111111}", "vbcable", 2, 2
        };
        AudioMixer::VirtualRenderEndpointCandidate steamVirtual{
            "uid-steam", "Steam Streaming Speakers", "{22222222-2222-2222-2222-222222222222}", "steam", 0, 2
        };

        // 1. 双独立虚拟声卡：虚拟麦与 Level-3 汇流分配互不冲突，即使 needVirtualMicRender=true 也零提示
        auto dual = AudioMixer::AllocateVirtualAudioRoles({ vbCable, vbCableDupPin, steamVirtual }, true, true);
        EXPECT_EQ(dual.distinctVirtualDeviceCount, 2u);
        EXPECT_EQ(dual.virtualMicRenderUid, "uid-vbcable");
        EXPECT_EQ(dual.level3BusRenderUid, "uid-steam");
        EXPECT_TRUE(!dual.level3UnavailableHint);

        // 2. 单虚拟声卡（含同 containerId 去重）：
        //    !needVirtualMicRender -> 允许分配给 Level-3
        auto singleNoMic = AudioMixer::AllocateVirtualAudioRoles({ vbCable, vbCableDupPin }, false, true);
        EXPECT_EQ(singleNoMic.distinctVirtualDeviceCount, 1u);
        EXPECT_EQ(singleNoMic.virtualMicRenderUid, "uid-vbcable");
        EXPECT_EQ(singleNoMic.level3BusRenderUid, "uid-vbcable");
        EXPECT_TRUE(!singleNoMic.level3UnavailableHint);

        //    needVirtualMicRender == true -> 虚拟麦优先，禁止同卡设为 Level-3 防串音回环，并置 level3UnavailableHint=true
        auto singleWithMic = AudioMixer::AllocateVirtualAudioRoles({ vbCable, vbCableDupPin }, true, true);
        EXPECT_EQ(singleWithMic.distinctVirtualDeviceCount, 1u);
        EXPECT_EQ(singleWithMic.virtualMicRenderUid, "uid-vbcable");
        EXPECT_TRUE(singleWithMic.level3BusRenderUid.empty());
        EXPECT_TRUE(singleWithMic.level3UnavailableHint);

        // 3. 无虚拟声卡：安全直出并置 level3UnavailableHint=true
        auto none = AudioMixer::AllocateVirtualAudioRoles({}, false, true);
        EXPECT_EQ(none.distinctVirtualDeviceCount, 0u);
        EXPECT_TRUE(none.virtualMicRenderUid.empty());
        EXPECT_TRUE(none.level3BusRenderUid.empty());
        EXPECT_TRUE(none.level3UnavailableHint);

        // 4. ResolveWindowsDefaultOutputPolicyWithRustTakeover Level-3 接管与 1024 组合硬不变量
        auto const lv3Active = AudioMixer::ResolveWindowsDefaultOutputPolicyWithRustTakeover(
            /*bypass=*/false, /*defLocal=*/true, /*defRemote=*/false,
            /*otherNeedLb=*/true, /*remoteSubSys=*/false, /*localMuted=*/false,
            /*wantAec=*/false, /*defIsSpk=*/true, /*rustTakeover=*/true,
            /*hasVirtualSilentSink=*/true);
        EXPECT_TRUE(lv3Active.defaultSlotUsesLocalLoopback);
        EXPECT_TRUE(lv3Active.needDefaultRenderSlot);
        EXPECT_TRUE(lv3Active.needLoopback);
        EXPECT_TRUE(!lv3Active.shouldSilenceDefault);
        EXPECT_TRUE(!lv3Active.shouldSuppressNonSelfDefaultSessions);

        for (int mask = 0; mask < (1 << 10); ++mask)
        {
            auto const d = AudioMixer::ResolveWindowsDefaultOutputPolicyWithRustTakeover(
                (mask & (1 << 0)) != 0,
                (mask & (1 << 1)) != 0,
                (mask & (1 << 2)) != 0,
                (mask & (1 << 3)) != 0,
                (mask & (1 << 4)) != 0,
                (mask & (1 << 5)) != 0,
                (mask & (1 << 6)) != 0,
                (mask & (1 << 7)) != 0,
                (mask & (1 << 8)) != 0,
                (mask & (1 << 9)) != 0);
            EXPECT_TRUE(!(d.needLoopback && d.shouldSuppressNonSelfDefaultSessions));
        }

        // 5. Config.h Level-3 WAL 与声学校准偏移持久化（非 Win32 内存桩往返验证）
        EXPECT_TRUE(Config::ClearAudioDefaultRenderRecoveryUid());
        EXPECT_TRUE(!Config::GetAudioDefaultRenderRecoveryUid().has_value());
        EXPECT_TRUE(Config::SetAudioDefaultRenderRecoveryUid(L"{0.0.0.00000000}.{phys-default-guid}"));
        auto recoveredUid = Config::GetAudioDefaultRenderRecoveryUid();
        EXPECT_TRUE(recoveredUid.has_value());
        EXPECT_EQ(*recoveredUid, std::wstring(L"{0.0.0.00000000}.{phys-default-guid}"));
        EXPECT_TRUE(Config::ClearAudioDefaultRenderRecoveryUid());
        EXPECT_TRUE(!Config::GetAudioDefaultRenderRecoveryUid().has_value());

        EXPECT_TRUE(Config::SetAudioEndpointAcousticOffsetMs("win::bt-a2dp", 38.5));
        EXPECT_TRUE(Config::SetAudioEndpointAcousticOffsetMs("win::hdmi", -400.0)); // 钳位 -250.0
        auto offBt = Config::GetAudioEndpointAcousticOffsetMs("win::bt-a2dp");
        auto offHdmi = Config::GetAudioEndpointAcousticOffsetMs("win::hdmi");
        EXPECT_TRUE(offBt.has_value());
        EXPECT_NEAR(*offBt, 38.5, 1e-6);
        EXPECT_TRUE(offHdmi.has_value());
        EXPECT_NEAR(*offHdmi, -250.0, 1e-6);
        EXPECT_TRUE(Config::ClearAudioEndpointAcousticOffset("win::bt-a2dp"));
        EXPECT_TRUE(Config::ClearAudioEndpointAcousticOffset("win::hdmi"));
        EXPECT_TRUE(!Config::GetAudioEndpointAcousticOffsetMs("win::bt-a2dp").has_value());
    }

    // 55. M5-1.7 & 2.3：实时收音电平无锁包络算法 + 稳态 postBufferHwLatencyUs（含 enginePeriodUs 与防锯齿污染）
    void TestMicLevelEnvelopeAndStablePostBufferLatency()
    {
        // 1. 噪声门限 r < 0.002 -> g = 0
        std::array<float, 480> subGate{};
        subGate.fill(0.0015f);
        EXPECT_NEAR(AudioMixer::MicLevelEnvelopeFollower::ComputeTargetGain(subGate.data(), subGate.size()), 0.0, 1e-9);

        AudioMixer::MicLevelEnvelopeFollower env;
        EXPECT_EQ(env.ProcessFrame(subGate.data(), subGate.size()), 0u);

        // 2. 对数映射精度与非对称平滑常数 alpha_atk ≈ 0.2835 / alpha_rel ≈ 0.0540
        EXPECT_NEAR(AudioMixer::MicLevelEnvelopeFollower::AttackAlpha(), 1.0 - std::exp(-10.0 / 30.0), 1e-9);
        EXPECT_NEAR(AudioMixer::MicLevelEnvelopeFollower::ReleaseAlpha(), 1.0 - std::exp(-10.0 / 180.0), 1e-9);
        EXPECT_TRUE(AudioMixer::MicLevelEnvelopeFollower::AttackAlpha() > 0.28
            && AudioMixer::MicLevelEnvelopeFollower::AttackAlpha() < 0.29);
        EXPECT_TRUE(AudioMixer::MicLevelEnvelopeFollower::ReleaseAlpha() > 0.053
            && AudioMixer::MicLevelEnvelopeFollower::ReleaseAlpha() < 0.055);

        std::array<float, 480> loud{};
        loud.fill(0.708f); // ~ -3 dBFS -> target = 1.0
        EXPECT_NEAR(AudioMixer::MicLevelEnvelopeFollower::ComputeTargetGain(loud.data(), loud.size()), 1.0, 1e-3);

        uint16_t const atk1 = env.ProcessFrame(loud.data(), loud.size());
        EXPECT_TRUE(atk1 >= 280u && atk1 <= 287u); // ~283
        for (int i = 0; i < 30; ++i)
        {
            (void)env.ProcessFrame(loud.data(), loud.size());
        }
        uint16_t const steadyLoud = env.ProcessFrame(loud.data(), loud.size());
        EXPECT_TRUE(steadyLoud >= 995u && steadyLoud <= 1000u);

        // 释放明显慢于上升：1 帧静音后仅衰减 ~5.4%
        std::array<float, 480> silent{};
        uint16_t const rel1 = env.ProcessFrame(silent.data(), silent.size());
        EXPECT_TRUE(rel1 >= 935u && rel1 <= 955u);
        env.Reset();
        EXPECT_EQ(env.ProcessFrame(silent.data(), silent.size()), 0u);

        // 3. 稳态 postBufferHwLatencyUs 计算（含 enginePeriodUs、蓝牙 A2DP 120ms / HFP 45ms 下限、不受锯齿 padding 污染）
        uint32_t const wiredLat = AudioMixer::ComputeStablePostBufferHwLatencyUs(5000u, 10000u, 20000u, false, false);
        EXPECT_EQ(wiredLat, 15000u); // streamLatencyUs + enginePeriodUs

        uint32_t const fallbackPeriodLat = AudioMixer::ComputeStablePostBufferHwLatencyUs(0u, 10000u, 20000u, false, false);
        EXPECT_EQ(fallbackPeriodLat, 20000u); // enginePeriodUs + enginePeriodUs

        uint32_t const btA2dpLat = AudioMixer::ComputeStablePostBufferHwLatencyUs(5000u, 10000u, 20000u, true, false);
        EXPECT_EQ(btA2dpLat, AudioMixer::kBluetoothA2dpMinPostBufferLatencyUs);
        EXPECT_EQ(btA2dpLat, 120000u);

        uint32_t const btHfpLat = AudioMixer::ComputeStablePostBufferHwLatencyUs(5000u, 10000u, 20000u, false, true);
        EXPECT_EQ(btHfpLat, AudioMixer::kBluetoothHfpMinPostBufferLatencyUs);
        EXPECT_EQ(btHfpLat, 45000u);

        // RT 帧间 padding 锯齿变化仅影响 dacOutputMonoUs，稳态 postBufferHwLatencyUs 恒定无震荡
        int64_t const dacPad0 = AudioMixer::ComputeDacOutputMonoUs(1000000LL, 0u, 48000u, wiredLat);
        int64_t const dacPad480 = AudioMixer::ComputeDacOutputMonoUs(1000000LL, 480u, 48000u, wiredLat);
        EXPECT_EQ(dacPad0, 1015000LL);
        EXPECT_EQ(dacPad480, 1025000LL);
        EXPECT_EQ(AudioMixer::QuantizeHwLatencyUs(wiredLat), 15000u);
    }

    void TestWave3AuditFixesMicTombstoneAndWiredStereoGuard()
    {
        // P0-1: MergeRemoteState 必须消费 remote.micReceiverStamps 中缺失于 remote.micReceivers 的墓碑 false，
        //       确保跨机切麦或关麦后 Windows 侧 + 路由彻底清零不残留。
        AudioMixer::DistributedAudioMixerState winState{};
        AudioMixer::StateReducer::ActivateMicRoute(winState, "win::mic1", "win", { 1, "win" });
        AudioMixer::StateReducer::ActivateMicRoute(winState, "win::mic1", "mac", { 2, "win" });
        EXPECT_TRUE(AudioMixer::ResolveMicReceiveEnabled(winState.micReceivers, "win"));
        EXPECT_TRUE(AudioMixer::ResolveMicReceiveEnabled(winState.micReceivers, "mac"));

        // 模拟 Mac 端点击另一只麦 mac::mic2 的 Mac +（清空其他主机 micReceivers 并写入 win 墓碑戳）
        AudioMixer::DistributedAudioMixerState macState = winState;
        AudioMixer::StateReducer::ActivateMicRoute(macState, "mac::mic2", "mac", { 3, "mac" });
        EXPECT_TRUE(macState.micReceivers.find("win") == macState.micReceivers.end());
        EXPECT_TRUE(macState.micReceiverStamps.find("win") != macState.micReceiverStamps.end());

        // Windows 合并 Mac 0x42 状态：win 必须从 true 被墓碑清零为 false！
        AudioMixer::StateReducer::MergeRemoteState(winState, macState);
        EXPECT_EQ(winState.activeMicGlobalId.value_or(""), "mac::mic2");
        EXPECT_TRUE(!AudioMixer::ResolveMicReceiveEnabled(winState.micReceivers, "win"));
        EXPECT_TRUE(AudioMixer::ResolveMicReceiveEnabled(winState.micReceivers, "mac"));

        // 随后 Mac 端关闭最后一个 Mac +（清空 activeMicGlobalId 与全部 micReceivers）
        AudioMixer::StateReducer::ActivateMicRoute(macState, "mac::mic2", "mac", { 4, "mac" });
        EXPECT_TRUE(!macState.activeMicGlobalId.has_value());
        AudioMixer::StateReducer::MergeRemoteState(winState, macState);
        EXPECT_TRUE(!winState.activeMicGlobalId.has_value());
        EXPECT_TRUE(!AudioMixer::ResolveMicReceiveEnabled(winState.micReceivers, "win"));
        EXPECT_TRUE(!AudioMixer::ResolveMicReceiveEnabled(winState.micReceivers, "mac"));

        // P1-1: 有线/USB/HDMI 含 "Stereo" 端点不得误判为蓝牙 A2DP；无 ContainerID 的未知品牌
        //       "Foo Stereo" 与同机 "Foo Hands-Free AG Audio" 仍须通过底名关联编组。
        EXPECT_TRUE(!AudioMixer::IsBluetoothAudioEndpointName("Speakers (Realtek High Definition Audio Stereo)"));
        EXPECT_TRUE(!AudioMixer::IsBluetoothAudioEndpointName("Stereo Mix (Realtek(R) Audio)"));
        EXPECT_TRUE(!AudioMixer::IsBluetoothAudioEndpointName("Redmi G Pro 27U (NVIDIA High Definition Audio Stereo)"));
        EXPECT_TRUE(AudioMixer::IsBluetoothAudioEndpointName("Headphones (AirPods Pro Stereo)"));

        AudioMixer::BluetoothHeadsetGroupTable table{};
        std::vector<AudioMixer::BluetoothHeadsetEndpointInfo> catalog = {
            { "wired-spk", "Speakers (Realtek Stereo)", "{11111111-1111-1111-1111-111111111111}", false, true, AudioMixer::AudioEndpointKind::BuiltInSpeaker },
            { "bt-a2dp", "Headphones (UnknownBrand Stereo)", "", false, true, AudioMixer::AudioEndpointKind::Headphones },
            { "bt-hfp-out", "Headset Earphone (UnknownBrand Hands-Free AG Audio)", "", false, true, AudioMixer::AudioEndpointKind::Headphones },
            { "bt-hfp-in", "Headset Microphone (UnknownBrand Hands-Free AG Audio)", "", true, true, AudioMixer::AudioEndpointKind::ExternalMic }
        };
        table.UpdateCatalog(catalog, 1000u);
        EXPECT_EQ(table.GroupCount(), 1u);
        EXPECT_TRUE(!table.IsA2dpRenderUid("wired-spk"));
        EXPECT_TRUE(table.IsA2dpRenderUid("bt-a2dp"));
        EXPECT_TRUE(table.AreInSameGroup("bt-a2dp", "bt-hfp-in"));
        EXPECT_TRUE(table.AreInSameGroup("bt-a2dp", "bt-hfp-out"));
    }

    // 58. Mission 3: 0x44 targetHostId 双向编解码、旧版无字段 JSON 与空白串归一化兼容
    void TestAudioGlobalVolumeStepTargetHostIdCodecCompat()
    {
        // 1) 携带 targetHostId 往返
        AudioMixer::AudioGlobalVolumeStepPacket targeted{};
        targeted.senderHostId = "win-host-1";
        targeted.action = "up";
        targeted.deltaPct = 6;
        targeted.eventId = 4201u;
        targeted.targetHostId = "mac-host-2";

        std::string const wireTargeted = AudioMixer::SerializeAudioGlobalVolumeStep(targeted);
        EXPECT_TRUE(wireTargeted.find("\"targetHostId\":\"mac-host-2\"") != std::string::npos);
        auto parsedTargeted = AudioMixer::ParseAudioGlobalVolumeStep(wireTargeted);
        EXPECT_TRUE(parsedTargeted.has_value());
        EXPECT_EQ(*parsedTargeted, targeted);

        // 2) targetHostId 为空串时序列化省略该键（对旧版零侵入）
        AudioMixer::AudioGlobalVolumeStepPacket legacy{ "win-host-1", "down", 4, 4202u };
        EXPECT_TRUE(legacy.targetHostId.empty());
        std::string const wireLegacy = AudioMixer::SerializeAudioGlobalVolumeStep(legacy);
        EXPECT_TRUE(wireLegacy.find("targetHostId") == std::string::npos);
        auto parsedLegacy = AudioMixer::ParseAudioGlobalVolumeStep(wireLegacy);
        EXPECT_TRUE(parsedLegacy.has_value());
        EXPECT_EQ(*parsedLegacy, legacy);

        // 3) 旧版无 targetHostId 字段 JSON 解析为空串
        std::string const rawOldJson = R"({"senderHostId":"mac-old","action":"mute","deltaPct":0,"eventId":77})";
        auto parsedOld = AudioMixer::ParseAudioGlobalVolumeStep(rawOldJson);
        EXPECT_TRUE(parsedOld.has_value());
        EXPECT_EQ(parsedOld->senderHostId, "mac-old");
        EXPECT_EQ(parsedOld->action, "mute");
        EXPECT_EQ(parsedOld->eventId, 77u);
        EXPECT_TRUE(parsedOld->targetHostId.empty());

        // 4) 纯空白 targetHostId 归一化为空串；前后空白自动裁切
        std::string const rawBlankTarget = R"({"senderHostId":"mac-1","action":"up","deltaPct":6,"eventId":78,"targetHostId":"  \t\n "})";
        auto parsedBlank = AudioMixer::ParseAudioGlobalVolumeStep(rawBlankTarget);
        EXPECT_TRUE(parsedBlank.has_value());
        EXPECT_TRUE(parsedBlank->targetHostId.empty());

        std::string const rawPaddedTarget = R"({"senderHostId":"mac-1","action":"up","deltaPct":6,"eventId":79,"targetHostId":"  win-9  "})";
        auto parsedPadded = AudioMixer::ParseAudioGlobalVolumeStep(rawPaddedTarget);
        EXPECT_TRUE(parsedPadded.has_value());
        EXPECT_EQ(parsedPadded->targetHostId, "win-9");
    }

    // 59. Mission 3: 定向 targetHostId 步进、PhysicalTopology 非活跃共享屏扬声器剔除、断连保护与跨机路由单次幂等
    void TestTargetedGlobalVolumeStepAndPhysicalTopologyFilter()
    {
        std::vector<std::string> const onlineHosts = { "mac-host", "win-host" };

        AudioMixer::AudioEndpointDescriptor winSpk{};
        winSpk.globalId = "win-host::spk";
        winSpk.hostId = "win-host";
        winSpk.hostShortName = "Windows";
        winSpk.platformUid = "spk";
        winSpk.displayName = "Speakers";
        winSpk.kind = AudioMixer::AudioEndpointKind::BuiltInSpeaker;
        winSpk.isOnline = true;

        AudioMixer::AudioEndpointDescriptor winSharedDispInactive{};
        winSharedDispInactive.globalId = "win-host::dp-27u";
        winSharedDispInactive.hostId = "win-host";
        winSharedDispInactive.hostShortName = "Windows";
        winSharedDispInactive.platformUid = "dp-27u";
        winSharedDispInactive.displayName = "Redmi DP Audio";
        winSharedDispInactive.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
        winSharedDispInactive.physicalDisplayKey = "XMI27B3-WIN-DP";
        winSharedDispInactive.isOnline = true;

        AudioMixer::AudioEndpointDescriptor macSharedDispActive{};
        macSharedDispActive.globalId = "mac-host::hdmi-27u";
        macSharedDispActive.hostId = "mac-host";
        macSharedDispActive.hostShortName = "MacBook";
        macSharedDispActive.platformUid = "hdmi-27u";
        macSharedDispActive.displayName = "Redmi HDMI Audio";
        macSharedDispActive.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
        macSharedDispActive.physicalDisplayKey = "XMI27B3-MAC-HDMI";
        macSharedDispActive.isOnline = true;

        AudioMixer::AudioEndpointDescriptor winHeadphonesForMac{};
        winHeadphonesForMac.globalId = "win-host::airpods";
        winHeadphonesForMac.hostId = "win-host";
        winHeadphonesForMac.hostShortName = "Windows";
        winHeadphonesForMac.platformUid = "airpods";
        winHeadphonesForMac.displayName = "AirPods Pro";
        winHeadphonesForMac.kind = AudioMixer::AudioEndpointKind::Headphones;
        winHeadphonesForMac.isOnline = true;

        AudioMixer::AudioEndpointDescriptor winSuspended{};
        winSuspended.globalId = "win-host::bt-suspended";
        winSuspended.hostId = "win-host";
        winSuspended.hostShortName = "Windows";
        winSuspended.platformUid = "bt-suspended";
        winSuspended.displayName = "Suspended BT";
        winSuspended.kind = AudioMixer::AudioEndpointKind::Headphones;
        winSuspended.isOnline = true;
        winSuspended.isSuspendedByDisconnect = true;

        std::vector<AudioMixer::AudioEndpointDescriptor> const catalog = {
            winSharedDispInactive,
            macSharedDispActive,
            winHeadphonesForMac,
            winSpk,
            winSuspended
        };

        // 构造物理拓扑：Redmi G Pro 27U 合并共享屏，当前活跃端口在 Mac (HDMI)，Windows (DP) 非活跃
        PhysicalTopology::ResolvedPhysicalTopology topo{};
        PhysicalTopology::ResolvedPhysicalMonitor sharedMon{};
        sharedMon.stableKey = "group:redmi27u";
        sharedMon.name = "Redmi G Pro 27U";
        sharedMon.merged = true;
        sharedMon.off = false;
        sharedMon.endpointKeys = {
            PhysicalTopology::MakeEndpointKey("mac-host", "XMI27B3-MAC-HDMI"),
            PhysicalTopology::MakeEndpointKey("win-host", "XMI27B3-WIN-DP")
        };
        PhysicalTopology::ResolvedPhysicalPort pMac{};
        pMac.portId = "hdmi";
        pMac.kind = "hdmi";
        pMac.host = 1;
        pMac.active = true;
        pMac.endpointKey = PhysicalTopology::MakeEndpointKey("mac-host", "XMI27B3-MAC-HDMI");
        PhysicalTopology::ResolvedPhysicalPort pWin{};
        pWin.portId = "dp";
        pWin.kind = "dp";
        pWin.host = 0;
        pWin.active = false;
        pWin.endpointKey = PhysicalTopology::MakeEndpointKey("win-host", "XMI27B3-WIN-DP");
        sharedMon.ports = { pMac, pWin };
        topo.monitors.push_back(sharedMon);

        auto const topoProj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(catalog, topo);
        EXPECT_TRUE(topoProj.IsEndpointInactive(winSharedDispInactive.globalId));
        EXPECT_TRUE(!topoProj.IsEndpointInactive(macSharedDispActive.globalId));

        AudioMixer::DistributedAudioMixerState st{};
        st.hostSources["win-host"] = { 100, 100, false, { 1, "win-host" } };
        st.hostSources["mac-host"] = { 80, 80, false, { 1, "mac-host" } };
        st.outputDevices[winSpk.globalId] = { 50, 50, false, { 1, "win-host" } };
        st.outputDevices[winSharedDispInactive.globalId] = { 45, 45, false, { 1, "win-host" } };
        st.outputDevices[macSharedDispActive.globalId] = { 60, 60, false, { 1, "mac-host" } };
        st.outputDevices[winHeadphonesForMac.globalId] = { 50, 50, false, { 1, "win-host" } };
        st.outputDevices[winSuspended.globalId] = { 30, 30, true, { 1, "win-host" } };

        // win-host 路由到本机扬声器 + 非活跃共享屏 + 已挂起蓝牙；mac-host 跨机路由到 win 的 AirPods + 活跃共享屏
        st.outputRoutes[winSpk.globalId] = { "win-host" };
        st.outputRoutes[winSharedDispInactive.globalId] = { "win-host" };
        st.outputRoutes[winSuspended.globalId] = { "win-host" };
        st.outputRoutes[macSharedDispActive.globalId] = { "mac-host" };
        st.outputRoutes[winHeadphonesForMac.globalId] = { "mac-host" };

        // 验证 ResolveTargetedRoutedOutputs 剔除非活跃共享屏并投影物理显示器名，且按 referenceHostId 对称稳定排序
        auto const macRouted = AudioMixer::ResolveTargetedRoutedOutputs(
            catalog, st, onlineHosts, "mac-host", "mac-host", topo);
        EXPECT_EQ(macRouted.size(), 2u);
        // referenceHostId = mac-host：mac-host 组排第 0，win-host 组排第 1
        EXPECT_EQ(macRouted[0].globalId, macSharedDispActive.globalId);
        EXPECT_EQ(macRouted[0].displayName, "Redmi G Pro 27U");
        EXPECT_EQ(macRouted[1].globalId, winHeadphonesForMac.globalId);

        auto const winRouted = AudioMixer::ResolveTargetedRoutedOutputs(
            catalog, st, onlineHosts, "win-host", "win-host", &topoProj);
        EXPECT_EQ(winRouted.size(), 1u);
        EXPECT_EQ(winRouted[0].globalId, winSpk.globalId);

        // 1) 定向步进 win-host：仅 winSpk 变化，非活跃共享屏、已挂起耳机与 mac 的路由均纹丝不动
        int const winChanged = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            st, catalog, onlineHosts, "up", 4, { 2, "win-host" }, "win-host", &topoProj);
        EXPECT_EQ(winChanged, 1);
        EXPECT_EQ(st.outputDevices[winSpk.globalId].volume, 54);
        EXPECT_EQ(st.outputDevices[winSharedDispInactive.globalId].volume, 45);
        EXPECT_EQ(st.outputDevices[winSuspended.globalId].volume, 30);
        EXPECT_TRUE(st.outputDevices[winSuspended.globalId].muted);
        EXPECT_EQ(st.outputDevices[macSharedDispActive.globalId].volume, 60);
        EXPECT_EQ(st.outputDevices[winHeadphonesForMac.globalId].volume, 50);

        // 2) 跨机音频路由场景（光标在 mac-host，用户按音量+ 步进 6%）：
        //    模拟 Sender(Windows) 与 Receiver(Mac) 各自持独立状态副本，经 0x44 单通道单次步进 + eventId 去重，严禁翻倍
        AudioMixer::DistributedAudioMixerState senderState = st;
        AudioMixer::DistributedAudioMixerState receiverState = st;
        AudioMixer::AudioEventDedupWindow receiverDedup;

        AudioMixer::AudioGlobalVolumeStepPacket pkt{ "win-host", "up", 6, 9001u, "mac-host" };
        int const senderCount = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            senderState, catalog, onlineHosts, pkt.action, pkt.deltaPct, { 3, "win-host" }, pkt.targetHostId, &topoProj);
        EXPECT_EQ(senderCount, 2);
        EXPECT_EQ(senderState.outputDevices[winHeadphonesForMac.globalId].volume, 56);
        EXPECT_EQ(senderState.outputDevices[macSharedDispActive.globalId].volume, 66);
        EXPECT_EQ(senderState.outputDevices[winSpk.globalId].volume, 54);

        auto wire = AudioMixer::SerializeAudioGlobalVolumeStep(pkt);
        auto rxPkt = AudioMixer::ParseAudioGlobalVolumeStep(wire);
        EXPECT_TRUE(rxPkt.has_value());
        EXPECT_TRUE(AudioMixer::ShouldAcceptGlobalVolumeStep(*rxPkt, "mac-host", receiverDedup));
        int const rxCount = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            receiverState, catalog, onlineHosts, rxPkt->action, rxPkt->deltaPct, { 3, "win-host" }, rxPkt->targetHostId, &topoProj);
        EXPECT_EQ(rxCount, 2);
        EXPECT_EQ(receiverState.outputDevices[winHeadphonesForMac.globalId].volume, 56);
        EXPECT_EQ(receiverState.outputDevices[macSharedDispActive.globalId].volume, 66);
        EXPECT_EQ(receiverState.outputDevices[winSpk.globalId].volume, 54);

        // 重复投递同一 eventId 被去重拒绝，绝不二次叠加到 62%
        EXPECT_TRUE(!AudioMixer::ShouldAcceptGlobalVolumeStep(*rxPkt, "mac-host", receiverDedup));
    }

    // 60. Mission 3: 全静音按「音量+」自动解静音双分支、"down"/"mute" 回归与 lastActiveOutputSetByHost 主机隔离
    void TestAllMutedVolumeUpAutoUnmuteAndPerHostIsolation()
    {
        std::vector<std::string> const onlineHosts = { "win", "mac" };
        auto makeOut = [](std::string gid, std::string hid, std::string hShort, std::string uid, std::string name, AudioMixer::AudioEndpointKind kind) {
            AudioMixer::AudioEndpointDescriptor d{};
            d.globalId = std::move(gid);
            d.hostId = std::move(hid);
            d.hostShortName = std::move(hShort);
            d.platformUid = std::move(uid);
            d.displayName = std::move(name);
            d.isInput = false;
            d.kind = kind;
            d.isOnline = true;
            return d;
        };
        AudioMixer::AudioEndpointDescriptor winA = makeOut("win::a", "win", "Win", "a", "Speaker A", AudioMixer::AudioEndpointKind::BuiltInSpeaker);
        AudioMixer::AudioEndpointDescriptor winB = makeOut("win::b", "win", "Win", "b", "Headphones B", AudioMixer::AudioEndpointKind::Headphones);
        AudioMixer::AudioEndpointDescriptor macA = makeOut("mac::a", "mac", "Mac", "a", "Mac Speaker", AudioMixer::AudioEndpointKind::BuiltInSpeaker);
        std::vector<AudioMixer::AudioEndpointDescriptor> const catalog = { winA, winB, macA };

        AudioMixer::DistributedAudioMixerState st{};
        st.outputRoutes["win::a"] = { "win" };
        st.outputRoutes["win::b"] = { "win" };
        st.outputRoutes["mac::a"] = { "mac" };

        // 分支 1：全静音且 volume = 50 -> 按 "up" +6 自动解静音并步进至 56
        st.outputDevices["win::a"] = { 50, 50, true, { 1, "win" } };
        st.outputDevices["win::b"] = { 50, 50, true, { 1, "win" } };
        st.outputDevices["mac::a"] = { 40, 40, false, { 1, "mac" } };
        int const unmutedFrom50 = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            st, catalog, onlineHosts, "up", 6, { 2, "win" }, "win");
        EXPECT_EQ(unmutedFrom50, 2);
        EXPECT_TRUE(!st.outputDevices["win::a"].muted);
        EXPECT_EQ(st.outputDevices["win::a"].volume, 56);
        EXPECT_EQ(st.outputDevices["win::a"].preMuteVolume, 56);
        EXPECT_TRUE(!st.outputDevices["win::b"].muted);
        EXPECT_EQ(st.outputDevices["win::b"].volume, 56);
        // mac 未受影响
        EXPECT_EQ(st.outputDevices["mac::a"].volume, 40);

        // 分支 2：部分静音（仅 win::a 活跃、win::b 手动静音）-> 按 "up" 仅步进 win::a，绝不误唤醒 win::b
        st.outputDevices["win::b"].muted = true;
        st.outputDevices["win::b"].volume = 30;
        int const partialUp = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            st, catalog, onlineHosts, "up", 4, { 3, "win" }, "win");
        EXPECT_EQ(partialUp, 1);
        EXPECT_EQ(st.outputDevices["win::a"].volume, 60);
        EXPECT_TRUE(st.outputDevices["win::b"].muted);
        EXPECT_EQ(st.outputDevices["win::b"].volume, 30);

        // 分支 3：对 win 按静音记录 lastActiveOutputSetByHost["win"] = { win::a }；对 mac 按静音隔离不覆盖 win
        int const muteWin = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            st, catalog, onlineHosts, "mute", 0, { 4, "win" }, "win");
        EXPECT_EQ(muteWin, 1);
        EXPECT_TRUE(st.outputDevices["win::a"].muted);
        EXPECT_EQ(st.lastActiveOutputSetByHost["win"], (std::vector<std::string>{ "win::a" }));

        int const muteMac = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            st, catalog, onlineHosts, "mute", 0, { 5, "mac" }, "mac");
        EXPECT_EQ(muteMac, 1);
        EXPECT_TRUE(st.outputDevices["mac::a"].muted);
        EXPECT_EQ(st.lastActiveOutputSetByHost["mac"], (std::vector<std::string>{ "mac::a" }));
        EXPECT_EQ(st.lastActiveOutputSetByHost["win"], (std::vector<std::string>{ "win::a" }));

        // 分支 4：全静音且 volume = 0 -> 按 "up" +6 仅恢复 savedSet (win::a) 并从 0 平滑起步至 6（>= 1 必有声）
        st.outputDevices["win::a"].volume = 0;
        st.outputDevices["win::a"].preMuteVolume = 60;
        int const unmutedFrom0 = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            st, catalog, onlineHosts, "up", 6, { 6, "win" }, "win");
        EXPECT_EQ(unmutedFrom0, 1);
        EXPECT_TRUE(!st.outputDevices["win::a"].muted);
        EXPECT_EQ(st.outputDevices["win::a"].volume, 6);
        EXPECT_EQ(st.outputDevices["win::a"].preMuteVolume, 6);
        EXPECT_TRUE(st.outputDevices["win::b"].muted); // 非上次活跃支路保持静音

        // 分支 5："down" 归零自动静音并记录 lastActiveOutputSetByHost；全静音下再按 "down" 保持不变
        int const downToZero = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            st, catalog, onlineHosts, "down", 10, { 7, "win" }, "win");
        EXPECT_EQ(downToZero, 1);
        EXPECT_EQ(st.outputDevices["win::a"].volume, 0);
        EXPECT_EQ(st.outputDevices["win::a"].preMuteVolume, 6);
        EXPECT_TRUE(st.outputDevices["win::a"].muted);

        int const downWhileMuted = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            st, catalog, onlineHosts, "down", 10, { 8, "win" }, "win");
        EXPECT_EQ(downWhileMuted, 0);
        EXPECT_EQ(st.outputDevices["win::a"].volume, 0);
        EXPECT_TRUE(st.outputDevices["win::a"].muted);

        // 静音键恢复：preMuteVolume == 6 正确恢复
        int const unmuteWin = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            st, catalog, onlineHosts, "mute", 0, { 9, "win" }, "win");
        EXPECT_EQ(unmuteWin, 1);
        EXPECT_TRUE(!st.outputDevices["win::a"].muted);
        EXPECT_EQ(st.outputDevices["win::a"].volume, 6);

        // 目标主机 0 路有效输出：不改任何状态
        st.outputRoutes["mac::a"].clear();
        int const zeroRouted = AudioMixer::StateReducer::ApplyGlobalVolumeStep(
            st, catalog, onlineHosts, "up", 6, { 10, "mac" }, "mac");
        EXPECT_EQ(zeroRouted, 0);
        EXPECT_TRUE(st.outputDevices["mac::a"].muted);
    }

    // 61. Mission 3: 极简混音 HUD 格式化全矩阵、短名安全截断、滑块目标主机、33ms 节流与跨机 HUD 落屏门控
    void TestMinimalVolumeHudFormattingThrottleAndCrossHostGating()
    {
        // 1) DeriveHudHostShortName：.local/.lan 剥离、Apple 机型归一、UTF-8 多字节 12 码点安全截断、零 Emoji 与兜底
        EXPECT_EQ(AudioMixer::DeriveHudHostShortName("Moker的MacBook Pro.local", true), "MacBook");
        EXPECT_EQ(AudioMixer::DeriveHudHostShortName("  Mac-Studio.LOCAL ", true), "Mac Studio");
        EXPECT_EQ(AudioMixer::DeriveHudHostShortName("Office Mac-mini.lan", true), "Mac mini");
        EXPECT_EQ(AudioMixer::DeriveHudHostShortName("Studio iMac 24", true), "iMac");
        EXPECT_EQ(AudioMixer::DeriveHudHostShortName("Mac-Pro.local", true), "Mac Pro");
        EXPECT_EQ(AudioMixer::DeriveHudHostShortName("DESKTOP-A1B2C3.LAN", false), "DESKTOP-A1B2");
        EXPECT_EQ(AudioMixer::DeriveHudHostShortName("My-Workstat-PC", false), "My-Workstat");
        // 15 个汉字安全截断至前 12 个 Unicode 码点（36 字节，无半截 UTF-8 字节）
        std::string const cjkShort = AudioMixer::DeriveHudHostShortName("张三的超级无敌台式机电脑工作站", false);
        EXPECT_EQ(cjkShort, "张三的超级无敌台式机电脑");
        EXPECT_EQ(cjkShort.size(), 36u);
        // 零 Emoji 清洗
        std::string const emojiCleaned = AudioMixer::DeriveHudHostShortName("Studio \xF0\x9F\x8E\xA7 PC", false);
        EXPECT_TRUE(emojiCleaned.find("\xF0\x9F") == std::string::npos);
        EXPECT_EQ(AudioMixer::DeriveHudHostShortName("   ", true), "Mac");
        EXPECT_EQ(AudioMixer::DeriveHudHostShortName(".local", false), "Windows");

        // 2) EffectiveCascadePercent 整数四舍五入与静音归零
        AudioMixer::DistributedAudioMixerState st{};
        st.hostSources["mac"] = { 80, 80, false, { 1, "mac" } };
        st.hostSources["win"] = { 50, 50, false, { 1, "win" } };
        st.outputDevices["mac::airpods"] = { 60, 60, false, { 1, "mac" } };
        st.outputDevices["mac::disp"] = { 76, 76, false, { 1, "mac" } };
        st.outputDevices["win::spk"] = { 51, 51, false, { 1, "win" } };
        st.outputDevices["win::muted"] = { 90, 90, true, { 1, "win" } };

        EXPECT_EQ(AudioMixer::EffectiveCascadePercent(st, "mac", "mac::airpods"), 48); // 80 * 60 / 100 = 48
        EXPECT_EQ(AudioMixer::EffectiveCascadePercent(st, "mac", "mac::disp"), 61);    // (80 * 76 + 50) / 100 = 61
        EXPECT_EQ(AudioMixer::EffectiveCascadePercent(st, "win", "win::spk"), 26);     // (50 * 51 + 50) / 100 = 26
        EXPECT_EQ(AudioMixer::EffectiveCascadePercent(st, "win", "win::muted"), 0);
        st.hostSources["mac"].muted = true;
        EXPECT_EQ(AudioMixer::EffectiveCascadePercent(st, "mac", "mac::airpods"), 0);
        st.hostSources["mac"].muted = false;

        // 3) FormatVolumeHudPresentation 三态矩阵（0 路 / 1 路 / N>=2 路主输出优先级、可闻均值、全静音）
        auto makeOut = [](std::string gid, std::string hid, std::string hShort, std::string uid, std::string name, AudioMixer::AudioEndpointKind kind) {
            AudioMixer::AudioEndpointDescriptor d{};
            d.globalId = std::move(gid);
            d.hostId = std::move(hid);
            d.hostShortName = std::move(hShort);
            d.platformUid = std::move(uid);
            d.displayName = std::move(name);
            d.isInput = false;
            d.kind = kind;
            d.isOnline = true;
            return d;
        };
        AudioMixer::AudioEndpointDescriptor airpods = makeOut("mac::airpods", "mac", "MacBook", "airpods", "AirPods Pro", AudioMixer::AudioEndpointKind::Headphones);
        AudioMixer::AudioEndpointDescriptor disp = makeOut("mac::disp", "mac", "MacBook", "disp", "Studio Display", AudioMixer::AudioEndpointKind::DisplaySpeaker);
        AudioMixer::AudioEndpointDescriptor mutedOut = makeOut("win::muted", "win", "Windows", "muted", "Desk Speaker", AudioMixer::AudioEndpointKind::ExternalSpeaker);
        std::vector<AudioMixer::AudioEndpointDescriptor> const catalog = { disp, airpods, mutedOut };
        std::vector<std::string> const onlineHosts = { "mac", "win" };

        // 0 路未连接输出
        auto const hudNone = AudioMixer::FormatVolumeHudPresentation(
            "MacBook-Pro.local", true, "mac", st, catalog, onlineHosts);
        EXPECT_EQ(hudNone.label, "MacBook · 未连接输出");
        EXPECT_EQ(hudNone.value, 0);
        EXPECT_TRUE(hudNone.muted);

        // 1 路输出（级联 80% * 60% = 48%）
        st.outputRoutes["mac::airpods"] = { "mac" };
        auto const hudSingle = AudioMixer::FormatVolumeHudPresentation(
            "MacBook-Pro.local", true, "mac", st, catalog, onlineHosts);
        EXPECT_EQ(hudSingle.label, "MacBook · AirPods Pro");
        EXPECT_EQ(hudSingle.value, 48);
        EXPECT_TRUE(!hudSingle.muted);

        // N >= 2 路输出（2 路可闻 48% & 61% + 1 路静音 -> 可闻均值 (48+61+1)/2 = 55%，总路数 3 显示 +2）
        st.outputRoutes["mac::disp"] = { "mac" };
        st.outputRoutes["win::muted"] = { "mac" };
        // 未指定 focusedOutputId -> 稳定排序首项为 Headphones (AirPods Pro)
        auto const hudMultiDefault = AudioMixer::FormatVolumeHudPresentation(
            "MacBook-Pro.local", true, "mac", st, catalog, onlineHosts);
        EXPECT_EQ(hudMultiDefault.label, "MacBook · AirPods Pro +2");
        EXPECT_EQ(hudMultiDefault.value, 55);
        EXPECT_TRUE(!hudMultiDefault.muted);

        // 指定 focusedOutputId 为可闻的 Studio Display -> 优先选 Studio Display
        auto const hudMultiFocused = AudioMixer::FormatVolumeHudPresentation(
            "MacBook-Pro.local", true, "mac", st, catalog, onlineHosts, "mac::disp");
        EXPECT_EQ(hudMultiFocused.label, "MacBook · Studio Display +2");
        EXPECT_EQ(hudMultiFocused.value, 55);
        EXPECT_TRUE(!hudMultiFocused.muted);

        // 指定 focusedOutputId 为静音的 Desk Speaker -> 因存在可闻支路，回退可闻首项 AirPods Pro
        auto const hudMultiFocusMuted = AudioMixer::FormatVolumeHudPresentation(
            "MacBook-Pro.local", true, "mac", st, catalog, onlineHosts, "win::muted");
        EXPECT_EQ(hudMultiFocusMuted.label, "MacBook · AirPods Pro +2");
        EXPECT_EQ(hudMultiFocusMuted.value, 55);
        EXPECT_TRUE(!hudMultiFocusMuted.muted);

        // 全静音多路 -> value = 0, muted = true，优先选 focusedOutputId
        st.outputDevices["mac::airpods"].muted = true;
        st.outputDevices["mac::disp"].muted = true;
        auto const hudAllMuted = AudioMixer::FormatVolumeHudPresentation(
            "MacBook-Pro.local", true, "mac", st, catalog, onlineHosts, "win::muted");
        EXPECT_EQ(hudAllMuted.label, "MacBook · Desk Speaker +2");
        EXPECT_EQ(hudAllMuted.value, 0);
        EXPECT_TRUE(hudAllMuted.muted);
        st.outputDevices["mac::airpods"].muted = false;
        st.outputDevices["mac::disp"].muted = false;

        // 4) ResolveSliderHudTarget 全分支 + 0 路独立输出直显
        auto const rHost = AudioMixer::ResolveSliderHudTarget(
            AudioMixer::SliderHudControlKind::HostControl, "mac", "win", st, onlineHosts);
        EXPECT_TRUE(!rHost.useDirectUnroutedOutput);
        EXPECT_EQ(rHost.targetHostId, "mac");

        auto const rMaster = AudioMixer::ResolveSliderHudTarget(
            AudioMixer::SliderHudControlKind::CollapsedMasterControl, "", "win", st, onlineHosts);
        EXPECT_TRUE(!rMaster.useDirectUnroutedOutput);
        EXPECT_EQ(rMaster.targetHostId, "win");

        // 1 路路由（仅路由 mac）-> 取唯一主机 mac
        auto const rOutSingle = AudioMixer::ResolveSliderHudTarget(
            AudioMixer::SliderHudControlKind::OutputControl, "mac::airpods", "win", st, onlineHosts);
        EXPECT_TRUE(!rOutSingle.useDirectUnroutedOutput);
        EXPECT_EQ(rOutSingle.targetHostId, "mac");
        EXPECT_EQ(rOutSingle.focusedOutputId, "mac::airpods");

        // 多路路由（同时路由 mac + win）-> 优先本机 win；若本机不在列表中则取首项 mac
        st.outputRoutes["mac::airpods"] = { "mac", "win" };
        auto const rOutMultiLocal = AudioMixer::ResolveSliderHudTarget(
            AudioMixer::SliderHudControlKind::OutputControl, "mac::airpods", "win", st, onlineHosts);
        EXPECT_EQ(rOutMultiLocal.targetHostId, "win");
        auto const rOutMultiOther = AudioMixer::ResolveSliderHudTarget(
            AudioMixer::SliderHudControlKind::OutputControl, "mac::airpods", "other", st, onlineHosts);
        EXPECT_EQ(rOutMultiOther.targetHostId, "mac");

        // 0 路未连线输出 -> 直显设备归属主机短名 + 设备自身音量/静音
        AudioMixer::AudioEndpointDescriptor unroutedOut = makeOut("win::dac", "win", "OfficePC.lan", "dac", "USB DAC", AudioMixer::AudioEndpointKind::ExternalSpeaker);
        st.outputDevices["win::dac"] = { 73, 73, false, { 2, "win" } };
        auto const rOutUnrouted = AudioMixer::ResolveSliderHudTarget(
            AudioMixer::SliderHudControlKind::OutputControl, "win::dac", "win", st, onlineHosts);
        EXPECT_TRUE(rOutUnrouted.useDirectUnroutedOutput);
        auto const hudDirect = AudioMixer::FormatDirectUnroutedOutputHudPresentation(unroutedOut, false, st);
        EXPECT_EQ(hudDirect.label, "OfficePC · USB DAC");
        EXPECT_EQ(hudDirect.value, 73);
        EXPECT_TRUE(!hudDirect.muted);

        // 极低非静音级联音量（20% * 2% = 0.4% -> 0% 且 muted == false）与 macOS 位级对称
        {
            AudioMixer::DistributedAudioMixerState lowSt{};
            lowSt.hostSources["win"] = { 20, 20, false, { 1, "win" } };
            auto lowO1 = makeOut("win::o1", "win", "Win", "o1", "Spk 1", AudioMixer::AudioEndpointKind::BuiltInSpeaker);
            auto lowO2 = makeOut("win::o2", "win", "Win", "o2", "Spk 2", AudioMixer::AudioEndpointKind::ExternalSpeaker);
            lowSt.outputDevices["win::o1"] = { 2, 2, false, { 1, "win" } };
            lowSt.outputDevices["win::o2"] = { 2, 2, false, { 1, "win" } };
            lowSt.outputRoutes["win::o1"] = { "win" };
            lowSt.outputRoutes["win::o2"] = { "win" };
            auto const singleLow = AudioMixer::FormatVolumeHudPresentation(
                "OfficePC", false, "win", lowSt, std::vector<AudioMixer::AudioEndpointDescriptor>{ lowO1 });
            EXPECT_EQ(singleLow.value, 0);
            EXPECT_TRUE(!singleLow.muted);
            auto const multiLow = AudioMixer::FormatVolumeHudPresentation(
                "OfficePC", false, "win", lowSt, std::vector<AudioMixer::AudioEndpointDescriptor>{ lowO1, lowO2 });
            EXPECT_EQ(multiLow.value, 0);
            EXPECT_TRUE(!multiLow.muted);
            // P2-2: 全静音且 volume==0, preMuteVolume==0 时按 mute 恢复应同步 preMuteVolume == 40
            lowSt.outputDevices["win::o1"] = { 0, 0, true, { 2, "win" } };
            lowSt.outputDevices["win::o2"] = { 0, 0, true, { 2, "win" } };
            AudioMixer::StateReducer::ApplyGlobalVolumeStep(
                lowSt,
                std::vector<AudioMixer::AudioEndpointDescriptor>{ lowO1, lowO2 },
                std::vector<std::string>{ "win" },
                "mute",
                0,
                { 3, "win" },
                "win");
            EXPECT_TRUE(!lowSt.outputDevices["win::o1"].muted);
            EXPECT_EQ(lowSt.outputDevices["win::o1"].volume, 40);
            EXPECT_EQ(lowSt.outputDevices["win::o1"].preMuteVolume, 40);
        }

        // 5) AudioHudPresentThrottle：800ms 语义去重 + 33ms 滑块尾沿合并 + 静音/极值/切屏/快捷键穿透
        AudioMixer::AudioHudPresentThrottle throttle;
        AudioMixer::AudioHudPresentKey k40{ "Windows · Speakers", 40, false, "disp1" };
        AudioMixer::AudioHudPresentKey k42{ "Windows · Speakers", 42, false, "disp1" };
        AudioMixer::AudioHudPresentKey k46{ "Windows · Speakers", 46, false, "disp1" };
        AudioMixer::AudioHudPresentKey k46Disp2{ "Windows · Speakers", 46, false, "disp2" };
        AudioMixer::AudioHudPresentKey k100{ "Windows · Speakers", 100, false, "disp1" };
        AudioMixer::AudioHudPresentKey kMuted{ "Windows · Speakers", 0, true, "disp1" };

        EXPECT_EQ(throttle.Evaluate(k40, 1000u, false).action, AudioMixer::AudioHudPresentAction::PresentNow);
        // 800ms 内相同载荷跳过
        EXPECT_EQ(throttle.Evaluate(k40, 1500u, false).action, AudioMixer::AudioHudPresentAction::Skip);
        // 快捷键 forceImmediate 立即穿透
        EXPECT_EQ(throttle.Evaluate(k40, 1510u, true).action, AudioMixer::AudioHudPresentAction::PresentNow);
        // 33ms 窗口内中间滑块帧合并延迟并保留最新帧
        auto const d1 = throttle.Evaluate(k42, 1520u, false);
        EXPECT_EQ(d1.action, AudioMixer::AudioHudPresentAction::DeferTrailing);
        EXPECT_EQ(d1.deferDelayMs, 23u);
        auto const d2 = throttle.Evaluate(k46, 1530u, false);
        EXPECT_EQ(d2.action, AudioMixer::AudioHudPresentAction::DeferTrailing);
        EXPECT_EQ(d2.deferDelayMs, 13u);
        EXPECT_TRUE(throttle.HasPendingTrailing());
        auto flushed = throttle.FlushTrailing(1543u);
        EXPECT_TRUE(flushed.has_value());
        EXPECT_EQ(*flushed, k46);
        EXPECT_TRUE(!throttle.HasPendingTrailing());
        // 33ms 窗口内跨显示器切换立即穿透（与 macOS 对称）
        EXPECT_EQ(throttle.Evaluate(k46Disp2, 1548u, false).action, AudioMixer::AudioHudPresentAction::PresentNow);
        // 100% 极值立即穿透
        EXPECT_EQ(throttle.Evaluate(k100, 1550u, false).action, AudioMixer::AudioHudPresentAction::PresentNow);
        // 静音翻转立即穿透
        EXPECT_EQ(throttle.Evaluate(kMuted, 1555u, false).action, AudioMixer::AudioHudPresentAction::PresentNow);
        // 超过 800ms 相同载荷重新放行
        EXPECT_EQ(throttle.Evaluate(kMuted, 2356u, false).action, AudioMixer::AudioHudPresentAction::PresentNow);

        // 6) 跨机 Sender / Receiver HUD 落屏门控
        EXPECT_TRUE(AudioMixer::ShouldPresentVolumeHudOnSender("win-1", "win-1"));
        EXPECT_TRUE(!AudioMixer::ShouldPresentVolumeHudOnSender("mac-2", "win-1"));
        EXPECT_TRUE(AudioMixer::ShouldPresentVolumeHudOnSender("", "win-1"));
        EXPECT_TRUE(AudioMixer::ShouldPresentVolumeHudOnReceiver("win-1", "win-1"));
        EXPECT_TRUE(!AudioMixer::ShouldPresentVolumeHudOnReceiver("mac-2", "win-1"));
        EXPECT_TRUE(!AudioMixer::ShouldPresentVolumeHudOnReceiver("", "win-1"));
        EXPECT_TRUE(!AudioMixer::ShouldPresentVolumeHudOnReceiver("   ", "win-1"));
    }

    // 62. RC-1A：Level-1 切入 Level-3 解静音门控与脏写缓存失效防假阴性吞写
    void TestLevel1ToLevel3SilenceTransitionAndPendingHwVolumeGate()
    {
        // 1) 纯状态门控真值表
        EXPECT_TRUE(AudioMixer::ShouldBlockHardwareVolumeWriteByLevel1Silence(false, true, "uid-realtek", "uid-realtek"));
        EXPECT_TRUE(!AudioMixer::ShouldBlockHardwareVolumeWriteByLevel1Silence(false, true, "uid-hdmi", "uid-realtek"));
        EXPECT_TRUE(!AudioMixer::ShouldBlockHardwareVolumeWriteByLevel1Silence(false, true, "uid-realtek", ""));
        EXPECT_TRUE(!AudioMixer::ShouldBlockHardwareVolumeWriteByLevel1Silence(false, false, "uid-realtek", "uid-realtek"));
        // Level-3 接管激活期间必须 100% 放行原物理默认端点的解静音与音量写请求
        EXPECT_TRUE(!AudioMixer::ShouldBlockHardwareVolumeWriteByLevel1Silence(true, true, "uid-realtek", "uid-realtek"));
        EXPECT_TRUE(!AudioMixer::ShouldBlockHardwareVolumeWriteByLevel1Silence(true, false, "uid-realtek", "uid-realtek"));

        // 2) CoalescedRoutingCoordinator：Level-1 拦截跳过必须触发 InvalidateEndpoint，防止解除 Level-1 后同值写请求被脏写缓存吞掉
        AudioMixer::CoalescedRoutingCoordinator coord;
        EXPECT_TRUE(coord.EnqueueHardwareVolumeIfDirty("uid-realtek", 65, false));
        auto drained1 = coord.TakePendingHardwareWrites();
        EXPECT_EQ(drained1.size(), 1u);
        for (auto const& [uid, req] : drained1)
        {
            (void)req;
            if (AudioMixer::ShouldBlockHardwareVolumeWriteByLevel1Silence(false, true, uid, "uid-realtek"))
            {
                coord.InvalidateEndpoint(uid);
            }
        }
        // 退出 Level-1 后以完全相同的目标 {65, false} 再次入队，必须返回 true 绝不被假阴性吞掉
        EXPECT_TRUE(coord.EnqueueHardwareVolumeIfDirty("uid-realtek", 65, false));
        auto drained2 = coord.TakePendingHardwareWrites();
        EXPECT_EQ(drained2.size(), 1u);
        EXPECT_TRUE(!AudioMixer::ShouldBlockHardwareVolumeWriteByLevel1Silence(false, false, "uid-realtek", "uid-realtek"));
        EXPECT_EQ(drained2["uid-realtek"].volume0To100, 65);
        EXPECT_TRUE(!drained2["uid-realtek"].muted);

        // 3) 切入 Level-3 时通过 SeedObservedHardwareState 对齐脏写缓存，后续新音量在 Level-3 期间 100% 放行
        coord.SeedObservedHardwareState("uid-realtek", 100, false);
        EXPECT_TRUE(!coord.EnqueueHardwareVolumeIfDirty("uid-realtek", 100, false));
        EXPECT_TRUE(coord.EnqueueHardwareVolumeIfDirty("uid-realtek", 70, false));
        auto drained3 = coord.TakePendingHardwareWrites();
        EXPECT_EQ(drained3.size(), 1u);
        EXPECT_TRUE(!AudioMixer::ShouldBlockHardwareVolumeWriteByLevel1Silence(true, false, "uid-realtek", "uid-realtek"));
    }

    // 63. RC-1B：Windows 本机多输出 Level-3 Rust D_group 与 150 周期 0 欠载端到端回归
    void TestWindowsLocalMultiOutputRustDGroupAndZeroUnderrun()
    {
        EXPECT_EQ(AudioMixer::kWindowsDefaultPostBufferHwLatencyUs, 20000u);
        EXPECT_EQ(AudioMixer::kWindowsWasapiLocalSyncMarginUs, 48000u);

        AudioMixer::RustAudioSyncBridge bridge;
        EXPECT_EQ(bridge.Create("11111111-2222-3333-4444-555555555555", "WinLevel3Host", "windows"), MD_OK);

        const MdAudioCaptureRing* capRing = nullptr;
        const MdAudioRenderContext* renderCtx1 = nullptr;
        const MdAudioRenderContext* renderCtx2 = nullptr;
        constexpr uint32_t kHwLatencyUs = 21332u;

        EXPECT_EQ(bridge.RegisterLocalEndpoint(
            0u, true, 48000u, 2u, 0u, "win::vbus-loopback", &capRing, nullptr), MD_OK);
        EXPECT_TRUE(capRing != nullptr);
        EXPECT_EQ(bridge.RegisterLocalEndpoint(
            1u, false, 48000u, 2u, kHwLatencyUs, "win::realtek", nullptr, &renderCtx1), MD_OK);
        EXPECT_TRUE(renderCtx1 != nullptr);
        EXPECT_EQ(bridge.RegisterLocalEndpoint(
            2u, false, 48000u, 2u, kHwLatencyUs, "win::hdmi", nullptr, &renderCtx2), MD_OK);
        EXPECT_TRUE(renderCtx2 != nullptr);

        EXPECT_EQ(bridge.SetSyncGroup(2u, 0u, false), MD_OK);

        MdCoreSnapshotPod pod{};
        EXPECT_EQ(bridge.ReadSnapshotPod(&pod), MD_OK);
        EXPECT_EQ(pod.header.audio_sync_group_active, 1u);

        std::vector<float> capPcm(480u * 2u, 0.5f);
        std::vector<float> out1(512u * 2u, 0.0f);
        std::vector<float> out2(512u * 2u, 0.0f);
        std::vector<uint8_t> mda2Buf(16384u, 0u);
        std::array<uint16_t, 32u> pktLens{};
        uint32_t const fanoutMask = (1u << 1u) | (1u << 2u);

        int64_t const t0 = AudioMixer::NowHostMonoUs();
        int64_t nextCapIdx = 0;
        float latePeak1 = 0.0f;
        float latePeak2 = 0.0f;

        for (int64_t cb = 0; cb < 150; ++cb)
        {
            int64_t const tRender = t0 + (cb * 512LL * 1000000LL) / 48000LL;
            while (t0 + nextCapIdx * 10000LL + 12000LL <= tRender)
            {
                int64_t const capTs = t0 + nextCapIdx * 10000LL;
                uint32_t const pushed = AudioMixer::RustAudioSyncBridge::PushSysCaptureRt(
                    capRing, capPcm.data(), 480u, capTs);
                EXPECT_EQ(pushed, 480u);

                size_t pktCount = 0u;
                size_t totalBytes = 0u;
                EXPECT_EQ(bridge.PumpLocalCapturePacketsFanout(
                    0u,
                    fanoutMask,
                    mda2Buf.data(),
                    mda2Buf.size(),
                    pktLens.data(),
                    pktLens.size(),
                    &pktCount,
                    &totalBytes), MD_OK);
                ++nextCapIdx;
            }

            int64_t const dacMonoUs = AudioMixer::ComputeDacOutputMonoUs(
                tRender, 512u, 48000u, kHwLatencyUs);
            MdRenderResult const rr1 = AudioMixer::RustAudioSyncBridge::RenderMixRt(
                renderCtx1, 1u, out1.data(), 512u, dacMonoUs);
            MdRenderResult const rr2 = AudioMixer::RustAudioSyncBridge::RenderMixRt(
                renderCtx2, 2u, out2.data(), 512u, dacMonoUs);
            EXPECT_EQ(rr1.frames_written, 512u);
            EXPECT_EQ(rr2.frames_written, 512u);
            EXPECT_EQ(rr1.underrun_occurred, 0u);
            EXPECT_EQ(rr2.underrun_occurred, 0u);

            if (cb >= 110)
            {
                for (float s : out1)
                {
                    float const a = std::fabs(s);
                    if (a > latePeak1) latePeak1 = a;
                }
                for (float s : out2)
                {
                    float const a = std::fabs(s);
                    if (a > latePeak2) latePeak2 = a;
                }
            }
        }

        MdAudioEndpointTelemetry tel1{};
        MdAudioEndpointTelemetry tel2{};
        EXPECT_EQ(bridge.ReadEndpointTelemetry(1u, tel1), MD_OK);
        EXPECT_EQ(bridge.ReadEndpointTelemetry(2u, tel2), MD_OK);
        EXPECT_EQ(tel1.underrun_callbacks, 0u);
        EXPECT_EQ(tel2.underrun_callbacks, 0u);
        EXPECT_TRUE(tel1.rendered_frames >= 150u * 512u);
        EXPECT_TRUE(tel2.rendered_frames >= 150u * 512u);
        EXPECT_TRUE(latePeak1 > 0.35f);
        EXPECT_TRUE(latePeak2 > 0.35f);
    }

    // 64. RC-1C：纯 AEC3 参考订阅绝不误抬 outputsPerSource / 触发 Level-3 / 激活伪 SyncGroup
    void TestPureAec3SubscriptionNeverInflatesFanoutOrTriggersLevel3OrSyncGroup()
    {
        // 1) 0x45 forAecOnly JSON 往返编解码与旧版向后兼容
        AudioMixer::AudioStreamSubscriptionPacket plain{};
        plain.subscriberHostId = "mac-host";
        plain.wantSystemAudio = true;
        plain.wantActiveMic = false;
        plain.targetUdpPort = 49530u;
        plain.maxActiveHwLatencyUs = 25000u;
        plain.forAecOnly = false;
        std::string const plainJson = AudioMixer::SerializeAudioStreamSubscription(plain);
        EXPECT_TRUE(plainJson.find("forAecOnly") == std::string::npos);
        auto parsedPlain = AudioMixer::ParseAudioStreamSubscription(plainJson);
        EXPECT_TRUE(parsedPlain.has_value());
        EXPECT_TRUE(!parsedPlain->forAecOnly);
        EXPECT_EQ(parsedPlain->maxActiveHwLatencyUs, 25000u);

        AudioMixer::AudioStreamSubscriptionPacket aecSub = plain;
        aecSub.maxActiveHwLatencyUs = 0u;
        aecSub.forAecOnly = true;
        std::string const aecJson = AudioMixer::SerializeAudioStreamSubscription(aecSub);
        EXPECT_TRUE(aecJson.find("\"forAecOnly\":true") != std::string::npos);
        EXPECT_TRUE(aecJson.find("maxActiveHwLatencyUs") == std::string::npos);
        auto parsedAec = AudioMixer::ParseAudioStreamSubscription(aecJson);
        EXPECT_TRUE(parsedAec.has_value());
        EXPECT_TRUE(parsedAec->forAecOnly);
        EXPECT_EQ(parsedAec->maxActiveHwLatencyUs, 0u);

        auto legacyParsed = AudioMixer::ParseAudioStreamSubscription(
            R"({"subscriberHostId":"mac-host","wantSystemAudio":true,"wantActiveMic":false,"targetUdpPort":49530})");
        EXPECT_TRUE(legacyParsed.has_value());
        EXPECT_TRUE(!legacyParsed->forAecOnly);
        EXPECT_EQ(legacyParsed->maxActiveHwLatencyUs, 0u);

        // 2) EvaluateRemoteSystemAudioSubscription 精准区分纯 AEC3 参考与真实远端播放
        auto const decAec = AudioMixer::StateReducer::EvaluateRemoteSystemAudioSubscription(
            true, false, true, true, true, true);
        EXPECT_TRUE(decAec.wantSystemAudio);
        EXPECT_TRUE(decAec.forAecOnly);

        auto const decPlayback = AudioMixer::StateReducer::EvaluateRemoteSystemAudioSubscription(
            true, true, true, true, true, true);
        EXPECT_TRUE(decPlayback.wantSystemAudio);
        EXPECT_TRUE(!decPlayback.forAecOnly);

        auto const decIdle = AudioMixer::StateReducer::EvaluateRemoteSystemAudioSubscription(
            true, false, false, false, false, false);
        EXPECT_TRUE(!decIdle.wantSystemAudio);
        EXPECT_TRUE(!decIdle.forAecOnly);

        // 3) ShouldCountUncatalogedRemotePlaybackSubscriber 三重护栏
        // 3a) Mac 纯 AEC3（maxActiveHwLatencyUs == 0）恒不计入扇出
        AudioMixer::AudioStreamSubscriptionPacket macAecNoFlag{};
        macAecNoFlag.subscriberHostId = "mac-host";
        macAecNoFlag.wantSystemAudio = true;
        macAecNoFlag.maxActiveHwLatencyUs = 0u;
        macAecNoFlag.forAecOnly = false;
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldCountUncatalogedRemotePlaybackSubscriber(macAecNoFlag, false));
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldCountUncatalogedRemotePlaybackSubscriber(macAecNoFlag, true));

        // 3b) 显式 forAecOnly == true 即使携带非零延迟亦恒返回 false
        AudioMixer::AudioStreamSubscriptionPacket explicitAec = macAecNoFlag;
        explicitAec.maxActiveHwLatencyUs = 25000u;
        explicitAec.forAecOnly = true;
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldCountUncatalogedRemotePlaybackSubscriber(explicitAec, false));

        // 3c) Mac 自播耳机（maxActiveHwLatencyUs == 180000）但目录已同步无跨机路由 -> peerKnown == true -> 返回 false
        AudioMixer::AudioStreamSubscriptionPacket macOwnHeadphone = macAecNoFlag;
        macOwnHeadphone.maxActiveHwLatencyUs = 180000u;
        macOwnHeadphone.forAecOnly = false;
        EXPECT_TRUE(!AudioMixer::StateReducer::ShouldCountUncatalogedRemotePlaybackSubscriber(macOwnHeadphone, true));

        // 3d) 冷握手目录未到前真实远端播放订阅（maxActiveHwLatencyUs == 25000, !forAecOnly, !peerKnown）-> 正常兜底计入
        AudioMixer::AudioStreamSubscriptionPacket coldPlayback = macAecNoFlag;
        coldPlayback.maxActiveHwLatencyUs = 25000u;
        coldPlayback.forAecOnly = false;
        EXPECT_TRUE(AudioMixer::StateReducer::ShouldCountUncatalogedRemotePlaybackSubscriber(coldPlayback, false));

        // 4) 纯 AEC3 下：Windows 仍运行轻量 ProcessLoopback 推流给对端，但 localSourceFanout == 1 -> remoteBudget == 0、不触发 Level-3 接管
        EXPECT_EQ(AudioMixer::ComputeRemoteSyncGroupBudgetUs(false, 1u, true, 0u), 0u);
        auto const pol = AudioMixer::ResolveWindowsDefaultOutputPolicyWithRustTakeover(
            /*bypass=*/false,
            /*defaultOutputRoutedLocal=*/true,
            /*defaultOutputHasActiveRemote=*/false,
            /*otherLocalOutputsNeedLoopback=*/false,
            /*remoteSubscribesLocalSys=*/true,
            /*localHostEffectivelySilent=*/false,
            /*wantAec=*/false,
            /*defaultIsLoudspeaker=*/true,
            /*rustLocalSyncTakeover=*/false,
            /*level3BusReady=*/false);
        EXPECT_TRUE(pol.needLoopback);
        EXPECT_TRUE(!pol.needDefaultRenderSlot);
        EXPECT_TRUE(!pol.shouldSilenceDefault);
    }

    // 65. RC-2A：个人耳机重连恢复硬件非静音态与有效音量，且绝不解静音内置扬声器
    void TestPersonalHeadphoneReconnectRestoresUnmutedStateWithoutUnmutingSpeaker()
    {
        std::string const hostId = "win-host-1";
        std::string const spkId = AudioMixer::MakeDeviceGlobalId(hostId, "uid-spk");
        std::string const hpId = AudioMixer::MakeDeviceGlobalId(hostId, "uid-airpods");

        AudioMixer::DistributedAudioMixerState state{};
        state.hostSources[hostId] = AudioMixer::VolumeMuteState{ 100, 100, false, { 1u, hostId } };
        state.outputDevices[spkId] = AudioMixer::VolumeMuteState{ 40, 40, true, { 2u, hostId } };
        state.outputDevices[hpId] = AudioMixer::VolumeMuteState{ 68, 68, false, { 3u, hostId } };
        state.outputRoutes[hpId] = { hostId };
        state.outputRouteStamps[hpId] = { 3u, hostId };

        AudioMixer::AudioEndpointDescriptor spk{};
        spk.globalId = spkId;
        spk.hostId = hostId;
        spk.platformUid = "uid-spk";
        spk.kind = AudioMixer::AudioEndpointKind::BuiltInSpeaker;
        spk.isOnline = true;

        AudioMixer::AudioEndpointDescriptor hp{};
        hp.globalId = hpId;
        hp.hostId = hostId;
        hp.platformUid = "uid-airpods";
        hp.kind = AudioMixer::AudioEndpointKind::Headphones;
        hp.isOnline = true;

        std::vector<AudioMixer::AudioEndpointDescriptor> catalog{ spk, hp };

        // 1) 耳机断连：防社死将其置为 muted + suspended，内置扬声器保持静音
        AudioMixer::EntityVersionStamp const discStamp{ 10u, hostId };
        auto const discRes = AudioMixer::StateReducer::HandleOutputDisconnected(
            state, catalog, hpId, discStamp, { hostId });
        EXPECT_TRUE(discRes.wasPersonalHeadphone);
        EXPECT_TRUE(discRes.shouldEngageLocalMuteGuard);
        EXPECT_TRUE(state.outputDevices[hpId].muted);
        EXPECT_EQ(state.outputDevices[hpId].preMuteVolume, 68);
        EXPECT_TRUE(state.outputDevices[spkId].muted);
        EXPECT_TRUE(!catalog[1].isOnline);
        EXPECT_TRUE(catalog[1].isSuspendedByDisconnect);

        // 2) 耳机重连上线（支持硬件音量 72%、未静音）：恢复耳机非静音态且 Lamport 戳严格递增，绝不解静音内置扬声器
        AudioMixer::EntityVersionStamp const reconnStamp{ 11u, hostId };
        auto const restored = AudioMixer::StateReducer::HandlePersonalHeadphoneReconnected(
            state, hpId, 72, false, true, reconnStamp);
        EXPECT_TRUE(!restored.muted);
        EXPECT_EQ(restored.volume, 72);
        EXPECT_EQ(restored.preMuteVolume, 72);
        EXPECT_TRUE(restored.stamp.lamportSeq > discStamp.lamportSeq);
        EXPECT_EQ(state.outputDevices[hpId], restored);
        EXPECT_TRUE(state.outputDevices[spkId].muted);

        // 3) 不支持硬件音量时回退保留 preMuteVolume（绝不落回 0）
        state.outputDevices[hpId].muted = true;
        state.outputDevices[hpId].preMuteVolume = 55;
        state.outputDevices[hpId].volume = 0;
        AudioMixer::EntityVersionStamp const reconnStamp2{ 12u, hostId };
        auto const restoredFallback = AudioMixer::StateReducer::HandlePersonalHeadphoneReconnected(
            state, hpId, 0, false, false, reconnStamp2);
        EXPECT_TRUE(!restoredFallback.muted);
        EXPECT_EQ(restoredFallback.volume, 55);
        EXPECT_EQ(restoredFallback.preMuteVolume, 55);
        EXPECT_TRUE(state.outputDevices[spkId].muted);
    }

    // 66. RC-2B + RC-2C：侧栏折叠主控音频双端等价汇总与音频引擎 ReadRustSnapshotPod 遥测验证
    void TestCollapsedMasterOutputSummaryCrossPlatformParity()
    {
        std::string const kDefaultTitle = "\xE9\x9F\xB3\xE9\xA2\x91\xE8\xBE\x93\xE5\x87\xBA";
        std::string const kTwoLinked = "2 \xE5\x8F\xB0\xE8\xBE\x93\xE5\x87\xBA\xE8\x81\x94\xE5\x8A\xA8";

        // 1) 空列表 / 全离线 / 全断连挂起 -> ("音频输出", 0, true)
        {
            auto const emptySum = AudioMixer::SummarizeCollapsedMasterOutputs({});
            EXPECT_EQ(emptySum.title, kDefaultTitle);
            EXPECT_EQ(emptySum.volume, 0u);
            EXPECT_TRUE(emptySum.muted);
            EXPECT_TRUE(emptySum.targetGlobalIds.empty());

            AudioMixer::CollapsedMasterOutputCandidate offlineHp{};
            offlineHp.globalId = "win::hp";
            offlineHp.displayName = "AirPods";
            offlineHp.volume = 60u;
            offlineHp.muted = false;
            offlineHp.isOnline = true;
            offlineHp.isSuspendedByDisconnect = true;
            offlineHp.hasEffectiveRoutes = true;
            auto const suspSum = AudioMixer::SummarizeCollapsedMasterOutputs({ offlineHp });
            EXPECT_EQ(suspSum.title, kDefaultTitle);
            EXPECT_EQ(suspSum.volume, 0u);
            EXPECT_TRUE(suspSum.muted);
        }

        // 2) 0 路由回退优先级：isFocused -> isDefaultSystemOutput -> isLocal -> firstOnline
        {
            AudioMixer::CollapsedMasterOutputCandidate remoteFirst{};
            remoteFirst.globalId = "mac::spk";
            remoteFirst.displayName = "MacBook Speakers";
            remoteFirst.volume = 42u;
            remoteFirst.muted = false;
            remoteFirst.isOnline = true;

            AudioMixer::CollapsedMasterOutputCandidate localNonDef{};
            localNonDef.globalId = "win::hdmi";
            localNonDef.displayName = "HDMI Display";
            localNonDef.volume = 55u;
            localNonDef.muted = false;
            localNonDef.isOnline = true;
            localNonDef.isLocal = true;

            AudioMixer::CollapsedMasterOutputCandidate localDef{};
            localDef.globalId = "win::realtek";
            localDef.displayName = "Realtek Speakers";
            localDef.volume = 33u;
            localDef.muted = false;
            localDef.isOnline = true;
            localDef.isLocal = true;
            localDef.isDefaultSystemOutput = true;

            AudioMixer::CollapsedMasterOutputCandidate focusedRemote = remoteFirst;
            focusedRemote.isFocused = true;

            // focused 最高优先
            auto const sFocused = AudioMixer::SummarizeCollapsedMasterOutputs(
                { remoteFirst, localNonDef, localDef, focusedRemote });
            EXPECT_EQ(sFocused.title, "MacBook Speakers");
            EXPECT_EQ(sFocused.volume, 42u);
            EXPECT_TRUE(!sFocused.muted);

            // 无 focused -> isDefaultSystemOutput
            auto const sDef = AudioMixer::SummarizeCollapsedMasterOutputs(
                { remoteFirst, localNonDef, localDef });
            EXPECT_EQ(sDef.title, "Realtek Speakers");
            EXPECT_EQ(sDef.volume, 33u);

            // 无 focused & 无 default -> isLocal
            auto const sLocal = AudioMixer::SummarizeCollapsedMasterOutputs(
                { remoteFirst, localNonDef });
            EXPECT_EQ(sLocal.title, "HDMI Display");
            EXPECT_EQ(sLocal.volume, 55u);

            // 无 focused/default/local -> 首台 validOnline
            auto const sFirst = AudioMixer::SummarizeCollapsedMasterOutputs({ remoteFirst });
            EXPECT_EQ(sFirst.title, "MacBook Speakers");
            EXPECT_EQ(sFirst.volume, 42u);
        }

        // 3) 1 未静音（33%）+ 1 静音（50%）已路由 -> 必显单台未静音设备名 + 33%，绝不误显 "2 台输出联动"
        {
            AudioMixer::CollapsedMasterOutputCandidate macMuted{};
            macMuted.globalId = "mac::spk";
            macMuted.displayName = "MacBook Speakers";
            macMuted.volume = 50u;
            macMuted.muted = true;
            macMuted.isOnline = true;
            macMuted.hasEffectiveRoutes = true;

            AudioMixer::CollapsedMasterOutputCandidate winLive{};
            winLive.globalId = "win::realtek";
            winLive.displayName = "Realtek Speakers";
            winLive.volume = 33u;
            winLive.muted = false;
            winLive.isOnline = true;
            winLive.isLocal = true;
            winLive.hasEffectiveRoutes = true;

            auto const sOneLive = AudioMixer::SummarizeCollapsedMasterOutputs({ macMuted, winLive });
            EXPECT_EQ(sOneLive.title, "Realtek Speakers");
            EXPECT_EQ(sOneLive.volume, 33u);
            EXPECT_TRUE(!sOneLive.muted);
            EXPECT_EQ(sOneLive.targetGlobalIds.size(), 1u);
            EXPECT_EQ(sOneLive.targetGlobalIds[0], "win::realtek");
        }

        // 4) >=2 未静音已路由 -> "<N> 台输出联动" + 四舍五入均值
        {
            AudioMixer::CollapsedMasterOutputCandidate a{};
            a.globalId = "win::realtek";
            a.displayName = "Realtek";
            a.volume = 33u;
            a.muted = false;
            a.isOnline = true;
            a.hasEffectiveRoutes = true;

            AudioMixer::CollapsedMasterOutputCandidate b{};
            b.globalId = "win::hdmi";
            b.displayName = "HDMI";
            b.volume = 68u;
            b.muted = false;
            b.isOnline = true;
            b.hasEffectiveRoutes = true;

            auto const sTwoLive = AudioMixer::SummarizeCollapsedMasterOutputs({ a, b });
            EXPECT_EQ(sTwoLive.title, kTwoLinked);
            EXPECT_EQ(sTwoLive.volume, 51u); // llround((33 + 68) / 2.0) == 51
            EXPECT_TRUE(!sTwoLive.muted);
            EXPECT_EQ(sTwoLive.targetGlobalIds.size(), 2u);
        }

        // 5) 全静音已路由（1 台 / >=2 台）
        {
            AudioMixer::CollapsedMasterOutputCandidate a{};
            a.globalId = "win::realtek";
            a.displayName = "Realtek";
            a.volume = 30u;
            a.muted = true;
            a.isOnline = true;
            a.hasEffectiveRoutes = true;

            auto const sOneMuted = AudioMixer::SummarizeCollapsedMasterOutputs({ a });
            EXPECT_EQ(sOneMuted.title, "Realtek");
            EXPECT_EQ(sOneMuted.volume, 30u);
            EXPECT_TRUE(sOneMuted.muted);

            AudioMixer::CollapsedMasterOutputCandidate b{};
            b.globalId = "win::hdmi";
            b.displayName = "HDMI";
            b.volume = 60u;
            b.muted = true;
            b.isOnline = true;
            b.hasEffectiveRoutes = true;

            auto const sTwoMuted = AudioMixer::SummarizeCollapsedMasterOutputs({ a, b });
            EXPECT_EQ(sTwoMuted.title, kTwoLinked);
            EXPECT_EQ(sTwoMuted.volume, 45u);
            EXPECT_TRUE(sTwoMuted.muted);
            EXPECT_EQ(sTwoMuted.targetGlobalIds.size(), 2u);
        }

        // 6) RC-2C：AudioMixerEngine::ReadRustSnapshotPod 独立音频 Rust 实例只读访问（不依赖 KVM）
        {
            AudioMixer::AudioMixerEngine engine;
            MdCoreSnapshotPod pod{};
            // 未创建 Rust 桥接前返回 false 且 pod 清零
            EXPECT_TRUE(!engine.ReadRustSnapshotPod(pod));
            EXPECT_EQ(pod.header.audio_sync_group_active, 0u);

            std::string const hostUuid = "22222222-3333-4444-5555-666666666666";
            EXPECT_TRUE(engine.Start(hostUuid, "WinTelemetryTest", AudioMixer::EngineCallbacks{}));
            // 触发音频 Rust 桥接懒初始化后 ReadRustSnapshotPod 返回 true
            EXPECT_TRUE(engine.StartAcousticChirpCalibration(hostUuid + "::spk-01"));
            EXPECT_TRUE(engine.ReadRustSnapshotPod(pod));
            EXPECT_EQ(pod.header.audio_sync_group_active, 0u);

            // Legacy 后端下 ReadRustSnapshotPod 必须返回 false
            engine.SetAudioEngineBackend(AudioMixer::AudioEngineBackend::Legacy);
            EXPECT_TRUE(!engine.ReadRustSnapshotPod(pod));
            engine.Stop();
        }
    }

    // 67. [必测 1] 双端 ContainerID 基类过滤（SystemDisplay::NormalizeContainerId & AudioMixer::NormalizeContainerIdUtf8）
    void TestContainerIdBaseFilteringCrossSubsystem()
    {
        // SystemDisplay::NormalizeContainerId (wide)
        EXPECT_EQ(SystemDisplay::NormalizeContainerId(L"00000000-0000-0000-ffff-ffffffffffff"), std::wstring{});
        EXPECT_EQ(SystemDisplay::NormalizeContainerId(L"{00000000-0000-0000-FFFF-FFFFFFFFFFFF}"), std::wstring{});
        EXPECT_EQ(SystemDisplay::NormalizeContainerId(L" \t{ 00000000-0000-0000-FfFf-FfFfFfFfFfFf }\r\n "), std::wstring{});
        EXPECT_EQ(SystemDisplay::NormalizeContainerId(L"{00000000-0000-0000-0000-000000000000}"), std::wstring{});
        EXPECT_EQ(
            SystemDisplay::NormalizeContainerId(L" {A1B2C3D4-E5F6-1234-5678-90ABCDEF1234} "),
            std::wstring(L"a1b2c3d4-e5f6-1234-5678-90abcdef1234"));

        // AudioMixer::NormalizeContainerIdUtf8 (UTF-8)
        EXPECT_EQ(AudioMixer::NormalizeContainerIdUtf8("00000000-0000-0000-ffff-ffffffffffff"), std::string{});
        EXPECT_EQ(AudioMixer::NormalizeContainerIdUtf8("{00000000-0000-0000-FFFF-FFFFFFFFFFFF}"), std::string{});
        EXPECT_EQ(AudioMixer::NormalizeContainerIdUtf8(" \t{ 00000000-0000-0000-FfFf-FfFfFfFfFfFf }\r\n "), std::string{});
        EXPECT_EQ(AudioMixer::NormalizeContainerIdUtf8("{00000000-0000-0000-0000-000000000000}"), std::string{});
        EXPECT_EQ(
            AudioMixer::NormalizeContainerIdUtf8(" {A1B2C3D4-E5F6-1234-5678-90ABCDEF1234} "),
            std::string("a1b2c3d4-e5f6-1234-5678-90abcdef1234"));
    }

    // 68. [必测 2] 实机复刻：双零序列号 XMI27B3（UID4354 HDMI 活跃 Windows + UID4352 DP 异机/非活跃 Mac）3 容器变体 × 4 排列 × 2 状态防反绑
    void TestDualZeroSerialXmi27b3NoSwapAcrossVariantsAndPermutations()
    {
        auto buildTopo = []() {
            PhysicalTopology::ResolvedPhysicalTopology topo{};
            PhysicalTopology::ResolvedPhysicalMonitor monWin{};
            monWin.stableKey = "grp:uid4354";
            monWin.groupId = "uid4354";
            monWin.name = "Redmi G Pro 27U (竖屏)";
            monWin.merged = true;
            monWin.endpointKeys = { R"(win|\\?\DISPLAY#XMI27B3#UID4354)", "mac|CG-4354" };
            monWin.ports = {
                PhysicalTopology::ResolvedPhysicalPort{ "p-win-4354", "grp:uid4354", "HDMI", "hdmi", 0, std::string("win"), std::string(R"(win|\\?\DISPLAY#XMI27B3#UID4354)"), true, true, true, true },
                PhysicalTopology::ResolvedPhysicalPort{ "p-mac-4354", "grp:uid4354", "DP", "dp", 1, std::string("mac"), std::string("mac|CG-4354"), true, false, true, true },
            };
            topo.monitors.push_back(monWin);

            PhysicalTopology::ResolvedPhysicalMonitor monMac{};
            monMac.stableKey = "grp:uid4352";
            monMac.groupId = "uid4352";
            monMac.name = "Redmi G Pro 27U (横屏)";
            monMac.merged = true;
            monMac.endpointKeys = { R"(win|\\?\DISPLAY#XMI27B3#UID4352)", "mac|CG-4352" };
            monMac.ports = {
                PhysicalTopology::ResolvedPhysicalPort{ "p-win-4352", "grp:uid4352", "DP", "dp", 0, std::string("win"), std::string(R"(win|\\?\DISPLAY#XMI27B3#UID4352)"), true, false, true, true },
                PhysicalTopology::ResolvedPhysicalPort{ "p-mac-4352", "grp:uid4352", "HDMI", "hdmi", 1, std::string("mac"), std::string("mac|CG-4352"), true, true, true, true },
            };
            topo.monitors.push_back(monMac);
            return topo;
        };

        auto const topo = buildTopo();

        struct ContainerVariant
        {
            std::string epDpCid;
            std::string epHdmiCid;
            std::string tgt4354Cid;
            std::string tgt4352Cid;
        };
        std::vector<ContainerVariant> const variants = {
            // 变体 1：全员携带 GUID_CONTAINER_ID_BASE
            { "{00000000-0000-0000-FFFF-FFFFFFFFFFFF}", "00000000-0000-0000-ffff-ffffffffffff",
              "{00000000-0000-0000-FFFF-FFFFFFFFFFFF}", "00000000-0000-0000-ffff-ffffffffffff" },
            // 变体 2：零序列号驱动 Bug 共享同一个非基类非全零 ContainerID C_shared
            { "55555555-6666-7777-8888-999999999999", "55555555-6666-7777-8888-999999999999",
              "55555555-6666-7777-8888-999999999999", "55555555-6666-7777-8888-999999999999" },
            // 变体 3：音频端点携带扩展坞/GPU 容器 C_dock，而显示器携带各自独立容器 C_mon1 / C_mon2（绝不错杀！）
            { "dddddddd-0000-0000-0000-000000000001", "dddddddd-0000-0000-0000-000000000001",
              "aaaaaaaa-1111-1111-1111-111111111111", "bbbbbbbb-2222-2222-2222-222222222222" },
        };

        for (auto const& v : variants)
        {
            for (int uid4352Inactive = 0; uid4352Inactive < 2; ++uid4352Inactive)
            {
                for (int epOrder = 0; epOrder < 2; ++epOrder)
                {
                    for (int tgtOrder = 0; tgtOrder < 2; ++tgtOrder)
                    {
                        AudioMixer::AudioEndpointDescriptor epDp{};
                        epDp.globalId = "win::{75576524-dp}";
                        epDp.hostId = "win";
                        epDp.platformUid = "{75576524-dp}";
                        epDp.displayName = "Redmi G Pro 27U (NVIDIA High Definition Audio)";
                        epDp.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
                        epDp.isOnline = true;

                        AudioMixer::AudioEndpointDescriptor epHdmi{};
                        epHdmi.globalId = "win::{37e6c98f-hdmi}";
                        epHdmi.hostId = "win";
                        epHdmi.platformUid = "{37e6c98f-hdmi}";
                        epHdmi.displayName = "Redmi G Pro 27U (NVIDIA High Definition Audio)";
                        epHdmi.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
                        epHdmi.isOnline = true;

                        std::vector<AudioMixer::AudioEndpointDescriptor> outputs = (epOrder == 0)
                            ? std::vector<AudioMixer::AudioEndpointDescriptor>{ epDp, epHdmi }
                            : std::vector<AudioMixer::AudioEndpointDescriptor>{ epHdmi, epDp };

                        AudioMixer::OnlineDisplaySpeakerTarget t4354{};
                        t4354.displayId = "mon-4354";
                        t4354.friendlyName = "Redmi G Pro 27U";
                        t4354.supportsBleOrAdb = true;
                        t4354.hasPhysicalDisplay = true;
                        t4354.containerId = v.tgt4354Cid;
                        t4354.transportFamily = "hdmi";
                        t4354.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#UID4354)";
                        t4354.isInactive = false;
                        t4354.edidManufacturerId = 0xA961u;
                        t4354.edidProductCodeId = 0x27B3u;

                        AudioMixer::OnlineDisplaySpeakerTarget t4352{};
                        t4352.displayId = "mon-4352";
                        t4352.friendlyName = "Redmi G Pro 27U";
                        t4352.supportsBleOrAdb = true;
                        t4352.hasPhysicalDisplay = true;
                        t4352.containerId = v.tgt4352Cid;
                        t4352.transportFamily = "dp";
                        t4352.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#UID4352)";
                        t4352.isInactive = (uid4352Inactive != 0);
                        t4352.edidManufacturerId = 0xA961u;
                        t4352.edidProductCodeId = 0x27B3u;

                        std::vector<AudioMixer::OnlineDisplaySpeakerTarget> targets = (tgtOrder == 0)
                            ? std::vector<AudioMixer::OnlineDisplaySpeakerTarget>{ t4352, t4354 }
                            : std::vector<AudioMixer::OnlineDisplaySpeakerTarget>{ t4354, t4352 };

                        std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints;
                        AudioMixer::LocalSpeakerHardwareHint hDp{};
                        hDp.containerId = v.epDpCid;
                        hDp.transportFamily = "dp";
                        hDp.jackConnType = "dp";
                        hDp.sinkDescription = "Redmi G Pro 27U";
                        hDp.edidManufacturerId = 0xA961u;
                        hDp.edidProductCodeId = 0x27B3u;
                        hDp.hasJackSinkInfo = true;
                        hints["{75576524-dp}"] = hDp;

                        AudioMixer::LocalSpeakerHardwareHint hHdmi{};
                        hHdmi.containerId = v.epHdmiCid;
                        hHdmi.transportFamily = "hdmi";
                        hHdmi.jackConnType = "hdmi";
                        hHdmi.sinkDescription = "Redmi G Pro 27U";
                        hHdmi.edidManufacturerId = 0xA961u;
                        hHdmi.edidProductCodeId = 0x27B3u;
                        hHdmi.hasJackSinkInfo = true;
                        hints["{37e6c98f-hdmi}"] = hHdmi;

                        size_t const bound = AudioMixer::BindDisplaySpeakersInPlace(outputs, targets, hints);
                        EXPECT_EQ(bound, 2u);

                        AudioMixer::AudioEndpointDescriptor const* outHdmi = nullptr;
                        AudioMixer::AudioEndpointDescriptor const* outDp = nullptr;
                        for (auto const& o : outputs)
                        {
                            if (o.platformUid == "{37e6c98f-hdmi}") outHdmi = &o;
                            if (o.platformUid == "{75576524-dp}") outDp = &o;
                        }
                        EXPECT_TRUE(outHdmi != nullptr && outDp != nullptr);
                        EXPECT_EQ(outHdmi->physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#UID4354)"));
                        EXPECT_EQ(outDp->physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#UID4352)"));

                        auto const proj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(outputs, topo);
                        EXPECT_TRUE(proj.IsEndpointVisible(outHdmi->globalId));
                        EXPECT_TRUE(!proj.IsEndpointVisible(outDp->globalId));
                        EXPECT_TRUE(proj.ShouldBlockDisplayHardwareMute(outDp->globalId));
                    }
                }
            }
        }
    }

    // 69. [必测 3] Pass A–F 全链路显式传输冲突硬拦截（DP 端点绝不得强绑 HDMI 目标）
    void TestExplicitTransportConflictBlockedAcrossAllPasses()
    {
        auto runSingleConflictCase = [](
            AudioMixer::AudioEndpointDescriptor ep,
            AudioMixer::OnlineDisplaySpeakerTarget target,
            AudioMixer::LocalSpeakerHardwareHint hint) -> size_t {
            std::vector<AudioMixer::AudioEndpointDescriptor> outputs{ std::move(ep) };
            std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints;
            hints[outputs[0].platformUid] = std::move(hint);
            size_t const bound = AudioMixer::BindDisplaySpeakersInPlace(outputs, { std::move(target) }, hints);
            if (bound != 0u || outputs[0].physicalDisplayKey.has_value() || outputs[0].linkedDisplayKey.has_value())
            {
                return 999u;
            }
            return bound;
        };

        auto makeBaseEp = [](std::string name) {
            AudioMixer::AudioEndpointDescriptor ep{};
            ep.globalId = "win::uid-dp";
            ep.hostId = "win";
            ep.platformUid = "uid-dp";
            ep.displayName = std::move(name);
            ep.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
            return ep;
        };
        auto makeBaseHdmiTarget = [](std::string name) {
            AudioMixer::OnlineDisplaySpeakerTarget t{};
            t.displayId = "mon-hdmi";
            t.friendlyName = std::move(name);
            t.supportsBleOrAdb = true;
            t.hasPhysicalDisplay = true;
            t.transportFamily = "hdmi";
            t.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#UID4354)";
            return t;
        };

        // Pass A: 相同唯一 ContainerID 但 ep=dp vs target=hdmi
        {
            auto t = makeBaseHdmiTarget("Generic Display");
            t.containerId = "12345678-1234-1234-1234-1234567890ab";
            AudioMixer::LocalSpeakerHardwareHint h{};
            h.containerId = "12345678-1234-1234-1234-1234567890ab";
            h.transportFamily = "dp";
            EXPECT_EQ(runSingleConflictCase(makeBaseEp("NVIDIA High Definition Audio"), t, h), 0u);
        }

        // Tier 1b (Pass A2): 相同 EDID XMI27B3 + 相同 SinkDescription 但 ep=dp vs target=hdmi
        {
            auto t = makeBaseHdmiTarget("Redmi G Pro 27U");
            t.edidManufacturerId = 0xA961u;
            t.edidProductCodeId = 0x27B3u;
            AudioMixer::LocalSpeakerHardwareHint h{};
            h.transportFamily = "dp";
            h.jackConnType = "dp";
            h.sinkDescription = "Redmi G Pro 27U";
            h.edidManufacturerId = 0xA961u;
            h.edidProductCodeId = 0x27B3u;
            h.hasJackSinkInfo = true;
            EXPECT_EQ(runSingleConflictCase(makeBaseEp("Redmi G Pro 27U"), t, h), 0u);
        }

        // Pass B: 名称完全匹配但 ep=dp vs target=hdmi
        {
            AudioMixer::LocalSpeakerHardwareHint h{};
            h.transportFamily = "dp";
            h.deviceDesc = "Studio Monitor";
            EXPECT_EQ(runSingleConflictCase(makeBaseEp("Studio Monitor (DP)"), makeBaseHdmiTarget("Studio Monitor"), h), 0u);
        }

        // Pass C: 仅接口字段不同（ep=dp vs target=hdmi）
        {
            AudioMixer::LocalSpeakerHardwareHint h{};
            h.transportFamily = "dp";
            EXPECT_EQ(runSingleConflictCase(makeBaseEp("Display Audio"), makeBaseHdmiTarget("Other Screen"), h), 0u);
        }

        // Pass D: hint 传入 epTransport="dp"，名称匹配 HDMI 屏
        {
            AudioMixer::LocalSpeakerHardwareHint h{};
            h.transportFamily = "dp";
            EXPECT_EQ(runSingleConflictCase(makeBaseEp("DELL U2723QE"), makeBaseHdmiTarget("DELL U2723QE"), h), 0u);
        }

        // Pass E: Redmi 关键字匹配但 ep=dp vs target=hdmi
        {
            AudioMixer::LocalSpeakerHardwareHint h{};
            h.transportFamily = "dp";
            EXPECT_EQ(runSingleConflictCase(makeBaseEp("Redmi 27U"), makeBaseHdmiTarget("Xiaomi Monitor"), h), 0u);
        }

        // Pass F: 全场唯一活跃 HDMI 屏 + 唯一 DP 端点（即使名称毫无关联也不得强绑）
        {
            AudioMixer::LocalSpeakerHardwareHint h{};
            h.transportFamily = "dp";
            EXPECT_EQ(runSingleConflictCase(makeBaseEp("NVIDIA High Definition Audio"), makeBaseHdmiTarget("LG UltraFine"), h), 0u);
        }
    }

    // 70. [必测 4] 同型号 + 同接口（双 XMI27B3 同走 HDMI）歧义双屏防误隐藏兜底（4a/4b/4c/4d）
    void TestSameModelSamePortAmbiguousDisplaysAntiFalseHide()
    {
        auto buildDualHdmiTopo = []() {
            PhysicalTopology::ResolvedPhysicalTopology topo{};
            PhysicalTopology::ResolvedPhysicalMonitor monWin{};
            monWin.stableKey = "grp:4354";
            monWin.groupId = "4354";
            monWin.name = "Redmi G Pro 27U (1)";
            monWin.merged = true;
            monWin.endpointKeys = { R"(win|\\?\DISPLAY#XMI27B3#UID4354)", "mac|CG-4354" };
            monWin.ports = {
                PhysicalTopology::ResolvedPhysicalPort{ "p-w1", "grp:4354", "HDMI", "hdmi", 0, std::string("win"), std::string(R"(win|\\?\DISPLAY#XMI27B3#UID4354)"), true, true, true, true },
                PhysicalTopology::ResolvedPhysicalPort{ "p-m1", "grp:4354", "DP", "dp", 1, std::string("mac"), std::string("mac|CG-4354"), true, false, true, true },
            };
            topo.monitors.push_back(monWin);

            PhysicalTopology::ResolvedPhysicalMonitor monMac{};
            monMac.stableKey = "grp:4352";
            monMac.groupId = "4352";
            monMac.name = "Redmi G Pro 27U (2)";
            monMac.merged = true;
            monMac.endpointKeys = { R"(win|\\?\DISPLAY#XMI27B3#UID4352)", "mac|CG-4352" };
            monMac.ports = {
                PhysicalTopology::ResolvedPhysicalPort{ "p-w2", "grp:4352", "HDMI", "hdmi", 0, std::string("win"), std::string(R"(win|\\?\DISPLAY#XMI27B3#UID4352)"), true, false, true, true },
                PhysicalTopology::ResolvedPhysicalPort{ "p-m2", "grp:4352", "DP", "dp", 1, std::string("mac"), std::string("mac|CG-4352"), true, true, true, true },
            };
            topo.monitors.push_back(monMac);
            return topo;
        };

        auto makeHdmiTarget = [](std::string id, std::string key, bool isInactive, bool ble) {
            AudioMixer::OnlineDisplaySpeakerTarget t{};
            t.displayId = std::move(id);
            t.friendlyName = "Redmi G Pro 27U";
            t.supportsBleOrAdb = ble;
            t.hasPhysicalDisplay = true;
            t.transportFamily = "hdmi";
            t.physicalDisplayKey = std::move(key);
            t.isInactive = isInactive;
            t.edidManufacturerId = 0xA961u;
            t.edidProductCodeId = 0x27B3u;
            return t;
        };

        auto makeHdmiEp = [](std::string uid) {
            AudioMixer::AudioEndpointDescriptor ep{};
            ep.globalId = "win::" + uid;
            ep.hostId = "win";
            ep.platformUid = std::move(uid);
            ep.displayName = "Redmi G Pro 27U";
            ep.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;
            ep.gainMode = AudioMixer::OutputGainControlMode::OsEndpointHardware;
            ep.isOnline = true;
            return ep;
        };

        auto makeHdmiHint = []() {
            AudioMixer::LocalSpeakerHardwareHint h{};
            h.transportFamily = "hdmi";
            h.jackConnType = "hdmi";
            h.sinkDescription = "Redmi G Pro 27U";
            h.edidManufacturerId = 0xA961u;
            h.edidProductCodeId = 0x27B3u;
            h.hasJackSinkInfo = true;
            return h;
        };

        auto const topo = buildDualHdmiTopo();

        // 子场景 4a（同 Phase 歧义）：2 个及 1 个 HDMI 端点均保持未绑定，全部 visible == true，2 端点稳定去重为 #1 / #2
        {
            std::vector<AudioMixer::OnlineDisplaySpeakerTarget> targets = {
                makeHdmiTarget("mon-4354", R"(\\?\DISPLAY#XMI27B3#UID4354)", false, true),
                makeHdmiTarget("mon-4352", R"(\\?\DISPLAY#XMI27B3#UID4352)", false, true),
            };
            // 2 个 HDMI 端点
            {
                std::vector<AudioMixer::AudioEndpointDescriptor> outputs = {
                    makeHdmiEp("uid-hdmi-b"),
                    makeHdmiEp("uid-hdmi-a"),
                };
                std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints = {
                    { "uid-hdmi-b", makeHdmiHint() },
                    { "uid-hdmi-a", makeHdmiHint() },
                };
                EXPECT_EQ(AudioMixer::BindDisplaySpeakersInPlace(outputs, targets, hints), 0u);
                EXPECT_TRUE(!outputs[0].physicalDisplayKey.has_value());
                EXPECT_TRUE(!outputs[1].physicalDisplayKey.has_value());
                EXPECT_EQ(outputs[1].displayName, "Redmi G Pro 27U #1");
                EXPECT_EQ(outputs[0].displayName, "Redmi G Pro 27U #2");
                auto const proj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(outputs, topo);
                EXPECT_TRUE(proj.IsEndpointVisible(outputs[0].globalId));
                EXPECT_TRUE(proj.IsEndpointVisible(outputs[1].globalId));
            }
            // 1 个 HDMI 端点
            {
                std::vector<AudioMixer::AudioEndpointDescriptor> outputs = { makeHdmiEp("uid-hdmi-only") };
                std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints = {
                    { "uid-hdmi-only", makeHdmiHint() },
                };
                EXPECT_EQ(AudioMixer::BindDisplaySpeakersInPlace(outputs, targets, hints), 0u);
                EXPECT_TRUE(!outputs[0].physicalDisplayKey.has_value());
                auto const proj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(outputs, topo);
                EXPECT_TRUE(proj.IsEndpointVisible(outputs[0].globalId));
            }
        }

        // 子场景 4b（跨 Phase 孪生歧义）：1 active HDMI + 1 inactive HDMI + 2 个仍在线的 HDMI 端点 -> Phase 1 & Phase 2 均不盲绑
        {
            std::vector<AudioMixer::OnlineDisplaySpeakerTarget> targets = {
                makeHdmiTarget("mon-4354", R"(\\?\DISPLAY#XMI27B3#UID4354)", false, true),
                makeHdmiTarget("mon-4352", R"(\\?\DISPLAY#XMI27B3#UID4352)", true, true),
            };
            std::vector<AudioMixer::AudioEndpointDescriptor> outputs = {
                makeHdmiEp("uid-hdmi-1"),
                makeHdmiEp("uid-hdmi-2"),
            };
            std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints = {
                { "uid-hdmi-1", makeHdmiHint() },
                { "uid-hdmi-2", makeHdmiHint() },
            };
            EXPECT_EQ(AudioMixer::BindDisplaySpeakersInPlace(outputs, targets, hints), 0u);
            EXPECT_TRUE(!outputs[0].physicalDisplayKey.has_value());
            EXPECT_TRUE(!outputs[1].physicalDisplayKey.has_value());
            auto const proj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(outputs, topo);
            EXPECT_TRUE(proj.IsEndpointVisible(outputs[0].globalId));
            EXPECT_TRUE(proj.IsEndpointVisible(outputs[1].globalId));
        }

        // 子场景 4c（软断开后仅剩单活跃端点）：1 active HDMI + 1 inactive HDMI + 仅 1 个在线 HDMI 端点 -> 正常绑定唯一活跃屏 UID4354
        {
            std::vector<AudioMixer::OnlineDisplaySpeakerTarget> targets = {
                makeHdmiTarget("mon-4354", R"(\\?\DISPLAY#XMI27B3#UID4354)", false, true),
                makeHdmiTarget("mon-4352", R"(\\?\DISPLAY#XMI27B3#UID4352)", true, false),
            };
            std::vector<AudioMixer::AudioEndpointDescriptor> outputs = { makeHdmiEp("uid-hdmi-alive") };
            std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints = {
                { "uid-hdmi-alive", makeHdmiHint() },
            };
            EXPECT_EQ(AudioMixer::BindDisplaySpeakersInPlace(outputs, targets, hints), 1u);
            EXPECT_EQ(outputs[0].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#UID4354)"));
            EXPECT_EQ(outputs[0].gainMode, AudioMixer::OutputGainControlMode::SmartMonitorBleAdb);
            auto const proj = AudioMixer::ResolvePhysicalTopologyAudioVisibility(outputs, topo);
            EXPECT_TRUE(proj.IsEndpointVisible(outputs[0].globalId));
        }

        // 子场景 4d（部分配对 BLE 不得制造伪唯一）：双同型同口 HDMI 屏仅 1 台 supportsBleOrAdb=true -> 仍保持未绑定
        {
            std::vector<AudioMixer::OnlineDisplaySpeakerTarget> targets = {
                makeHdmiTarget("mon-4354", R"(\\?\DISPLAY#XMI27B3#UID4354)", false, true),
                makeHdmiTarget("mon-4352", R"(\\?\DISPLAY#XMI27B3#UID4352)", false, false),
            };
            std::vector<AudioMixer::AudioEndpointDescriptor> outputs = {
                makeHdmiEp("uid-hdmi-1"),
                makeHdmiEp("uid-hdmi-2"),
            };
            std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints = {
                { "uid-hdmi-1", makeHdmiHint() },
                { "uid-hdmi-2", makeHdmiHint() },
            };
            EXPECT_EQ(AudioMixer::BindDisplaySpeakersInPlace(outputs, targets, hints), 0u);
            EXPECT_TRUE(!outputs[0].physicalDisplayKey.has_value());
            EXPECT_TRUE(!outputs[1].physicalDisplayKey.has_value());
        }
    }

    // 71. [必测 5] Tier 1b 硬件线索精确消歧（EDID 大小端兼容 + SinkDescription + 双显卡 AdapterLuid）
    void TestTier1bEdidEndiannessSinkDescAndMultiGpuLuidDisambiguation()
    {
        // 5a: 双 HDMI 不同型号（XMI27B3 vs DELA1B2），同时验证 ManufacturerId 小端 (0xA961/0xAC10) 与大端 (0x61A9/0x10AC) 驱动字节序
        for (int bigEndianDriver = 0; bigEndianDriver < 2; ++bigEndianDriver)
        {
            AudioMixer::AudioEndpointDescriptor epDel{};
            epDel.globalId = "win::uid-del";
            epDel.hostId = "win";
            epDel.platformUid = "uid-del";
            epDel.displayName = "NVIDIA High Definition Audio";
            epDel.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;

            AudioMixer::AudioEndpointDescriptor epXmi{};
            epXmi.globalId = "win::uid-xmi";
            epXmi.hostId = "win";
            epXmi.platformUid = "uid-xmi";
            epXmi.displayName = "NVIDIA High Definition Audio";
            epXmi.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;

            std::vector<AudioMixer::AudioEndpointDescriptor> outputs = { epDel, epXmi };

            // 目标侧仅提供 physicalDisplayKey（测试自动从 7 位 PnP ID 反解 EDID IDs）
            AudioMixer::OnlineDisplaySpeakerTarget tXmi{};
            tXmi.displayId = "mon-xmi";
            tXmi.friendlyName = "Display A";
            tXmi.supportsBleOrAdb = true;
            tXmi.hasPhysicalDisplay = true;
            tXmi.transportFamily = "hdmi";
            tXmi.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#UID1)";

            AudioMixer::OnlineDisplaySpeakerTarget tDel{};
            tDel.displayId = "mon-del";
            tDel.friendlyName = "Display B";
            tDel.supportsDdc = true;
            tDel.hasPhysicalDisplay = true;
            tDel.transportFamily = "hdmi";
            tDel.physicalDisplayKey = R"(\\?\DISPLAY#DELA1B2#UID2)";

            AudioMixer::LocalSpeakerHardwareHint hDel{};
            hDel.transportFamily = "hdmi";
            hDel.jackConnType = "hdmi";
            hDel.edidManufacturerId = (bigEndianDriver != 0) ? uint16_t(0x10ACu) : uint16_t(0xAC10u);
            hDel.edidProductCodeId = 0xA1B2u;
            hDel.hasJackSinkInfo = true;

            AudioMixer::LocalSpeakerHardwareHint hXmi{};
            hXmi.transportFamily = "hdmi";
            hXmi.jackConnType = "hdmi";
            hXmi.edidManufacturerId = (bigEndianDriver != 0) ? uint16_t(0x61A9u) : uint16_t(0xA961u);
            hXmi.edidProductCodeId = 0x27B3u;
            hXmi.hasJackSinkInfo = true;

            std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints = {
                { "uid-del", hDel },
                { "uid-xmi", hXmi },
            };

            size_t const bound = AudioMixer::BindDisplaySpeakersInPlace(outputs, { tXmi, tDel }, hints);
            EXPECT_EQ(bound, 2u);
            EXPECT_EQ(outputs[0].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#DELA1B2#UID2)"));
            EXPECT_EQ(outputs[1].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#UID1)"));
        }

        // 5b: 双 HDMI 通过独立 ELD SinkDescription 精确消歧（即使 deviceDesc 均为通用驱动名）
        {
            AudioMixer::AudioEndpointDescriptor ep1{};
            ep1.globalId = "win::uid-s1";
            ep1.hostId = "win";
            ep1.platformUid = "uid-s1";
            ep1.displayName = "NVIDIA High Definition Audio";
            ep1.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;

            AudioMixer::AudioEndpointDescriptor ep2{};
            ep2.globalId = "win::uid-s2";
            ep2.hostId = "win";
            ep2.platformUid = "uid-s2";
            ep2.displayName = "NVIDIA High Definition Audio";
            ep2.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;

            std::vector<AudioMixer::AudioEndpointDescriptor> outputs = { ep1, ep2 };

            AudioMixer::OnlineDisplaySpeakerTarget t1{};
            t1.displayId = "mon-1";
            t1.friendlyName = "Studio Pro 32";
            t1.hasPhysicalDisplay = true;
            t1.transportFamily = "hdmi";
            t1.physicalDisplayKey = R"(\\?\DISPLAY#ABC1111#UID1)";

            AudioMixer::OnlineDisplaySpeakerTarget t2{};
            t2.displayId = "mon-2";
            t2.friendlyName = "Creator OLED 27";
            t2.hasPhysicalDisplay = true;
            t2.transportFamily = "hdmi";
            t2.physicalDisplayKey = R"(\\?\DISPLAY#DEF2222#UID2)";

            AudioMixer::LocalSpeakerHardwareHint h1{};
            h1.transportFamily = "hdmi";
            h1.deviceDesc = "NVIDIA High Definition Audio";
            h1.sinkDescription = "Creator OLED 27";

            AudioMixer::LocalSpeakerHardwareHint h2{};
            h2.transportFamily = "hdmi";
            h2.deviceDesc = "NVIDIA High Definition Audio";
            h2.sinkDescription = "Studio Pro 32";

            std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints = {
                { "uid-s1", h1 },
                { "uid-s2", h2 },
            };
            EXPECT_EQ(AudioMixer::BindDisplaySpeakersInPlace(outputs, { t1, t2 }, hints), 2u);
            EXPECT_EQ(outputs[0].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#DEF2222#UID2)"));
            EXPECT_EQ(outputs[1].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#ABC1111#UID1)"));
        }

        // 5c: 双同型号 XMI27B3 均走 HDMI，分别接核显 (L1) 与独显 (L2)，通过多显卡 sinkPortLuid == adapterLuid 精确 1:1 绑定
        {
            uint64_t const luidIgpu = SystemDisplay::PackAdapterLuid(0x00014a10u, 0);
            uint64_t const luidDgpu = SystemDisplay::PackAdapterLuid(0x00014a20u, 0);

            AudioMixer::AudioEndpointDescriptor epDgpu{};
            epDgpu.globalId = "win::uid-dgpu";
            epDgpu.hostId = "win";
            epDgpu.platformUid = "uid-dgpu";
            epDgpu.displayName = "Redmi G Pro 27U";
            epDgpu.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;

            AudioMixer::AudioEndpointDescriptor epIgpu{};
            epIgpu.globalId = "win::uid-igpu";
            epIgpu.hostId = "win";
            epIgpu.platformUid = "uid-igpu";
            epIgpu.displayName = "Redmi G Pro 27U";
            epIgpu.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;

            std::vector<AudioMixer::AudioEndpointDescriptor> outputs = { epDgpu, epIgpu };

            AudioMixer::OnlineDisplaySpeakerTarget tIgpu{};
            tIgpu.displayId = "mon-igpu";
            tIgpu.friendlyName = "Redmi G Pro 27U";
            tIgpu.hasPhysicalDisplay = true;
            tIgpu.transportFamily = "hdmi";
            tIgpu.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#IGPU_1)";
            tIgpu.adapterLuid = luidIgpu;
            tIgpu.edidManufacturerId = 0xA961u;
            tIgpu.edidProductCodeId = 0x27B3u;

            AudioMixer::OnlineDisplaySpeakerTarget tDgpu{};
            tDgpu.displayId = "mon-dgpu";
            tDgpu.friendlyName = "Redmi G Pro 27U";
            tDgpu.hasPhysicalDisplay = true;
            tDgpu.transportFamily = "hdmi";
            tDgpu.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#DGPU_2)";
            tDgpu.adapterLuid = luidDgpu;
            tDgpu.edidManufacturerId = 0xA961u;
            tDgpu.edidProductCodeId = 0x27B3u;

            AudioMixer::LocalSpeakerHardwareHint hDgpu{};
            hDgpu.transportFamily = "hdmi";
            hDgpu.jackConnType = "hdmi";
            hDgpu.sinkPortLuid = luidDgpu;
            hDgpu.edidManufacturerId = 0xA961u;
            hDgpu.edidProductCodeId = 0x27B3u;
            hDgpu.hasJackSinkInfo = true;

            AudioMixer::LocalSpeakerHardwareHint hIgpu{};
            hIgpu.transportFamily = "hdmi";
            hIgpu.jackConnType = "hdmi";
            hIgpu.sinkPortLuid = luidIgpu;
            hIgpu.edidManufacturerId = 0xA961u;
            hIgpu.edidProductCodeId = 0x27B3u;
            hIgpu.hasJackSinkInfo = true;

            std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints = {
                { "uid-dgpu", hDgpu },
                { "uid-igpu", hIgpu },
            };

            EXPECT_EQ(AudioMixer::BindDisplaySpeakersInPlace(outputs, { tIgpu, tDgpu }, hints), 2u);
            EXPECT_EQ(outputs[0].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#DGPU_2)"));
            EXPECT_EQ(outputs[1].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#IGPU_1)"));
        }

        // 5d: 多显卡（核显活跃 + 独显非活跃，双同型号 HDMI）但音频驱动均未填 ELD PortId (sinkPortLuid == 0)：
        //     跨阶段孪生守卫必须依然生效，严禁 Phase 1 盲猜错绑
        {
            uint64_t const luidIgpu = SystemDisplay::PackAdapterLuid(0x00014a10u, 0);
            uint64_t const luidDgpu = SystemDisplay::PackAdapterLuid(0x00014a20u, 0);

            AudioMixer::AudioEndpointDescriptor ep1{};
            ep1.globalId = "win::uid-zero-1";
            ep1.hostId = "win";
            ep1.platformUid = "uid-zero-1";
            ep1.displayName = "Redmi G Pro 27U";
            ep1.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;

            AudioMixer::AudioEndpointDescriptor ep2{};
            ep2.globalId = "win::uid-zero-2";
            ep2.hostId = "win";
            ep2.platformUid = "uid-zero-2";
            ep2.displayName = "Redmi G Pro 27U";
            ep2.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;

            std::vector<AudioMixer::AudioEndpointDescriptor> outputs = { ep1, ep2 };

            AudioMixer::OnlineDisplaySpeakerTarget tIgpu{};
            tIgpu.displayId = "mon-igpu";
            tIgpu.friendlyName = "Redmi G Pro 27U";
            tIgpu.hasPhysicalDisplay = true;
            tIgpu.transportFamily = "hdmi";
            tIgpu.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#IGPU_ACT)";
            tIgpu.adapterLuid = luidIgpu;
            tIgpu.edidManufacturerId = 0xA961u;
            tIgpu.edidProductCodeId = 0x27B3u;
            tIgpu.isInactive = false;

            AudioMixer::OnlineDisplaySpeakerTarget tDgpu{};
            tDgpu.displayId = "mon-dgpu";
            tDgpu.friendlyName = "Redmi G Pro 27U";
            tDgpu.hasPhysicalDisplay = true;
            tDgpu.transportFamily = "hdmi";
            tDgpu.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#DGPU_INACT)";
            tDgpu.adapterLuid = luidDgpu;
            tDgpu.edidManufacturerId = 0xA961u;
            tDgpu.edidProductCodeId = 0x27B3u;
            tDgpu.isInactive = true;

            AudioMixer::LocalSpeakerHardwareHint hNoPort{};
            hNoPort.transportFamily = "hdmi";
            hNoPort.jackConnType = "hdmi";
            hNoPort.sinkPortLuid = 0u;
            hNoPort.edidManufacturerId = 0xA961u;
            hNoPort.edidProductCodeId = 0x27B3u;
            hNoPort.hasJackSinkInfo = true;

            std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints = {
                { "uid-zero-1", hNoPort },
                { "uid-zero-2", hNoPort },
            };

            EXPECT_EQ(AudioMixer::BindDisplaySpeakersInPlace(outputs, { tIgpu, tDgpu }, hints), 0u);
            EXPECT_TRUE(!outputs[0].physicalDisplayKey.has_value());
            EXPECT_TRUE(!outputs[1].physicalDisplayKey.has_value());
        }

        // 5e: 多显卡（核显活跃无端点 + 独显非活跃有明确 sinkPortLuid == luidDgpu 端点）：
        //     严禁跨 GPU 错绑到核显活跃屏，而是在 Phase 2 精确绑定到独显屏
        {
            uint64_t const luidIgpu = SystemDisplay::PackAdapterLuid(0x00014a10u, 0);
            uint64_t const luidDgpu = SystemDisplay::PackAdapterLuid(0x00014a20u, 0);

            AudioMixer::AudioEndpointDescriptor epDgpu{};
            epDgpu.globalId = "win::uid-only-dgpu";
            epDgpu.hostId = "win";
            epDgpu.platformUid = "uid-only-dgpu";
            epDgpu.displayName = "Redmi G Pro 27U";
            epDgpu.kind = AudioMixer::AudioEndpointKind::DisplaySpeaker;

            std::vector<AudioMixer::AudioEndpointDescriptor> outputs = { epDgpu };

            AudioMixer::OnlineDisplaySpeakerTarget tIgpu{};
            tIgpu.displayId = "mon-igpu";
            tIgpu.friendlyName = "Redmi G Pro 27U";
            tIgpu.hasPhysicalDisplay = true;
            tIgpu.transportFamily = "hdmi";
            tIgpu.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#IGPU_ACT)";
            tIgpu.adapterLuid = luidIgpu;
            tIgpu.edidManufacturerId = 0xA961u;
            tIgpu.edidProductCodeId = 0x27B3u;
            tIgpu.isInactive = false;

            AudioMixer::OnlineDisplaySpeakerTarget tDgpu{};
            tDgpu.displayId = "mon-dgpu";
            tDgpu.friendlyName = "Redmi G Pro 27U";
            tDgpu.hasPhysicalDisplay = true;
            tDgpu.transportFamily = "hdmi";
            tDgpu.physicalDisplayKey = R"(\\?\DISPLAY#XMI27B3#DGPU_INACT)";
            tDgpu.adapterLuid = luidDgpu;
            tDgpu.edidManufacturerId = 0xA961u;
            tDgpu.edidProductCodeId = 0x27B3u;
            tDgpu.isInactive = true;

            AudioMixer::LocalSpeakerHardwareHint hDgpu{};
            hDgpu.transportFamily = "hdmi";
            hDgpu.jackConnType = "hdmi";
            hDgpu.sinkPortLuid = luidDgpu;
            hDgpu.edidManufacturerId = 0xA961u;
            hDgpu.edidProductCodeId = 0x27B3u;
            hDgpu.hasJackSinkInfo = true;

            std::map<std::string, AudioMixer::LocalSpeakerHardwareHint> hints = {
                { "uid-only-dgpu", hDgpu },
            };

            EXPECT_EQ(AudioMixer::BindDisplaySpeakersInPlace(outputs, { tIgpu, tDgpu }, hints), 1u);
            EXPECT_EQ(outputs[0].physicalDisplayKey, std::optional<std::string>(R"(\\?\DISPLAY#XMI27B3#DGPU_INACT)"));
        }
    }

    // 72. [必测 6] [AudioTopoBind] 诊断报告双表渲染、隐私脱敏防误伤与 AudioTopoDiagDeduper::Reset()
    void TestAudioTopoBindDiagnosticReportSanitizationAndDeduperReset()
    {
        // 1. 诊断格式化辅助校验
        EXPECT_EQ(AudioMixer::FormatPackedLuidDiag(0u), "-");
        EXPECT_EQ(AudioMixer::FormatPackedLuidDiag(SystemDisplay::PackAdapterLuid(0x00014a20u, 0)), "0:0x00014a20");
        EXPECT_EQ(AudioMixer::FormatEdidIdsDiag(0u, 0u), "-");
        EXPECT_EQ(AudioMixer::FormatEdidIdsDiag(0xA961u, 0x27B3u), "XMI27B3(0xa961:0x27b3)");
        EXPECT_EQ(AudioMixer::FormatEdidIdsDiag(0x61A9u, 0x27B3u), "XMI27B3(0x61a9:0x27b3)");

        // 2. DiagnosticReportBuilder 双表渲染与脱敏验证
        DiagnosticReport::ReportInput input{};
        input.appVersion = "2.9.0";
        input.osPlatform = "Windows";
        input.osVersion = "11 24H2";
        input.defaultAudioOutputCategory = DiagnosticReport::AudioOutputCategory::HdmiDp;
        input.audioRoutingPolicy = "FollowActiveOutputDevice";
        input.includeAudioTopoSection = true;

        DiagnosticReport::AudioTopoEndpointReportEntry epEntry{};
        epEntry.hostTag = "local";
        epEntry.uid = "{0.0.0.00000000}.{37e6c98f-1111-2222-3333-444444444444}";
        epEntry.name = "Redmi G Pro 27U (Zhang's AirPods fallback 192.168.1.99)";
        epEntry.epCid = "-";
        epEntry.epTr = "hdmi";
        epEntry.jackConn = "hdmi";
        epEntry.portId = "0:0x00014a20";
        epEntry.edidIds = "XMI27B3(0xa961:0x27b3)";
        epEntry.sinkDesc = "Redmi G Pro 27U";
        epEntry.boundKey = R"(\\?\DISPLAY#XMI27B3#5&abc&0&UID4354)";
        epEntry.visible = true;
        epEntry.projName = "Redmi G Pro 27U (MySecretWorkstation SN12345678)";
        input.audioTopoEndpoints.push_back(epEntry);

        DiagnosticReport::AudioTopoTargetReportEntry tgtEntry{};
        tgtEntry.displayKey = R"(\\.\DISPLAY1)";
        tgtEntry.name = "Redmi G Pro 27U";
        tgtEntry.active = true;
        tgtEntry.targetCid = "-";
        tgtEntry.targetTr = "hdmi";
        tgtEntry.adapterLuid = "0:0x00014a20";
        tgtEntry.vidpnTargetId = "4354";
        tgtEntry.connectorInstance = 1u;
        tgtEntry.edidIds = "XMI27B3(0xa961:0x27b3)";
        input.audioTopoTargets.push_back(tgtEntry);

        DiagnosticReport::SanitizationContext ctx{};
        ctx.hostName = "MySecretWorkstation";
        ctx.userName = "AliceSecret";
        ctx.knownSerialNumbers.push_back("SN12345678");
        ctx.rawAudioDeviceNames.push_back("Zhang's AirPods");

        auto const report = DiagnosticReport::BuildSanitizedReport(input, ctx);
        std::string const& md = report.markdown;

        // 完整结构化标题与全部关键诊断字段必须保留
        EXPECT_TRUE(md.find("#### Audio Topology Binding ([AudioTopoBind])") != std::string::npos);
        EXPECT_TRUE(md.find("##### WASAPI Display Endpoints (1)") != std::string::npos);
        EXPECT_TRUE(md.find("##### Physical Display Targets (1)") != std::string::npos);
        EXPECT_TRUE(md.find("0:0x00014a20") != std::string::npos);
        EXPECT_TRUE(md.find("XMI27B3(0xa961:0x27b3)") != std::string::npos);
        EXPECT_TRUE(md.find(R"(\\.\DISPLAY1)") != std::string::npos);
        EXPECT_TRUE(md.find(R"(\\?\DISPLAY#XMI27B3#5&abc&0&UID4354)") != std::string::npos);
        EXPECT_TRUE(md.find("4354") != std::string::npos);
        EXPECT_TRUE(md.find("Redmi G Pro 27U") != std::string::npos);

        // 敏感信息零泄露（主机名 / IP / 序列号 / 个人耳机名）
        EXPECT_TRUE(md.find("MySecretWorkstation") == std::string::npos);
        EXPECT_TRUE(md.find("192.168.1.99") == std::string::npos);
        EXPECT_TRUE(md.find("SN12345678") == std::string::npos);
        EXPECT_TRUE(md.find("Zhang's AirPods") == std::string::npos);

        // UNC 文件共享路径仍必须 100% 脱敏（只放行 \\.\DISPLAY）
        std::string const uncSanitized = DiagnosticReport::SanitizeDiagnosticText(
            R"(path=\\filesrv\share\secret.txt disp=\\.\DISPLAY2)", ctx);
        EXPECT_TRUE(uncSanitized.find("filesrv") == std::string::npos);
        EXPECT_TRUE(uncSanitized.find(R"(\\.\DISPLAY2)") != std::string::npos);

        // 3. AudioTopoDiagDeduper 去重与 ClearLogs 重置语义
        AudioMixer::AudioTopoDiagDeduper deduper;
        EXPECT_TRUE(!deduper.HasEmitted());
        EXPECT_TRUE(deduper.ShouldEmitAndRecord("sig-v1"));
        EXPECT_TRUE(deduper.HasEmitted());
        EXPECT_EQ(deduper.LastSignature(), "sig-v1");
        EXPECT_TRUE(!deduper.ShouldEmitAndRecord("sig-v1"));
        EXPECT_TRUE(deduper.ShouldEmitAndRecord("sig-v2"));
        EXPECT_TRUE(!deduper.ShouldEmitAndRecord("sig-v2"));
        deduper.Reset();
        EXPECT_TRUE(!deduper.HasEmitted());
        EXPECT_TRUE(deduper.ShouldEmitAndRecord("sig-v2"));
        EXPECT_TRUE(!deduper.ShouldEmitAndRecord("sig-v2"));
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
    RunTest("ExponentialBackoffAndWakeReset", TestExponentialBackoffAndWakeReset);
    RunTest("AudioHResultFormatterAndLogThrottler", TestAudioHResultFormatterAndLogThrottler);
    RunTest("AsyncGenerationCoalescerAndDirtyHwVolume", TestAsyncGenerationCoalescerAndDirtyHwVolume);
    RunTest("LamportClockSyncOnFullStatePacketAndStepDedup", TestLamportClockSyncOnFullStatePacketAndStepDedup);
    RunTest("InPlaceDisplaySpeakerCatalogBinding", TestInPlaceDisplaySpeakerCatalogBinding);
    RunTest("TelemetryHeartbeatIdleSilentAndActiveDeltas", TestTelemetryHeartbeatIdleSilentAndActiveDeltas);
    RunTest("AudioPrefixAndChangeDedupHelper", TestAudioPrefixAndChangeDedupHelper);
    RunTest("Ipv6LinkLocalScopeFormattingAndValidation", TestIpv6LinkLocalScopeFormattingAndValidation);
    RunTest("WindowsDefaultOutputRoutingAndSilenceTruthTable", TestWindowsDefaultOutputRoutingAndSilenceTruthTable);
    RunTest("BindDisplaySpeakersRejectsOffHostUnplugged", TestBindDisplaySpeakersRejectsOffHostUnplugged);
    RunTest("ActiveGatedAsrcUnderrunAndBlockCounting", TestActiveGatedAsrcUnderrunAndBlockCounting);
    RunTest("MicHardwareMutePolicyAndAntiDoubleAttenuation", TestMicHardwareMutePolicyAndAntiDoubleAttenuation);
    RunTest("MicReceiveDefaultAndMergeFallbackLww", TestMicReceiveDefaultAndMergeFallbackLww);
    RunTest("PhysicalHostGroupingAndStableSortInvariance", TestPhysicalHostGroupingAndStableSortInvariance);
    RunTest("TelemetryIncludesMicAndVirtualMicCounters", TestTelemetryIncludesMicAndVirtualMicCounters);
    RunTest("PerOutputRoutingLwwAndStateOperations", TestPerOutputRoutingLwwAndStateOperations);
    RunTest("LegacyStateSyncCompatAndExplicitEmptyRoutes", TestLegacyStateSyncCompatAndExplicitEmptyRoutes);
    RunTest("PerOutputAec3GatingAndUnroutedVolumeKeyImmunity", TestPerOutputAec3GatingAndUnroutedVolumeKeyImmunity);
    RunTest("ProportionalMasterTargetsAndDialMath", TestProportionalMasterTargetsAndDialMath);
    RunTest("OwnMiDisplaySessionIdentifierGuard", TestOwnMiDisplaySessionIdentifierGuard);
    RunTest("RustAudioSyncBridgeBackendAndRtContext", TestRustAudioSyncBridgeBackendAndRtContext);
    RunTest("Mda1Tag64InteroperabilityContract", TestMda1Tag64InteroperabilityContract);
    RunTest("AudioMixerEngineRustBackendAndCalibrationApi", TestAudioMixerEngineRustBackendAndCalibrationApi);
    RunTest("MediaClockMapping", TestMediaClockMapping);
    RunTest("AudioSessionHelloAntiLossAndSelfHealPolicy", TestAudioSessionHelloAntiLossAndSelfHealPolicy);
    RunTest("RemoteSystemAudioSubscriptionPolicyAndIdleGuard", TestRemoteSystemAudioSubscriptionPolicyAndIdleGuard);
    RunTest("DirectBypassPureSoftwareDuplicateDisplaysQpcAndRustTelemetry", TestDirectBypassPureSoftwareDuplicateDisplaysQpcAndRustTelemetry);
    RunTest("M5RealDeviceAudioInvariantsAndGuards", TestM5RealDeviceAudioInvariantsAndGuards);
    RunTest("AudioCatalogPhysicalDisplayKeyRoundTripAndLegacyCompat", TestAudioCatalogPhysicalDisplayKeyRoundTripAndLegacyCompat);
    RunTest("ContainerIdAndTransportFamilyDisplaySpeakerBinding", TestContainerIdAndTransportFamilyDisplaySpeakerBinding);
    RunTest("PhysicalTopologyAudioNormalizationAndNoSharedAmpMute", TestPhysicalTopologyAudioNormalizationAndNoSharedAmpMute);
    RunTest("MonitorAudioTransfer10sWindow", TestMonitorAudioTransfer10sWindow);
    RunTest("TwoPhaseDisplaySpeakerBindingAndEndToEndTopologyNaming", TestTwoPhaseDisplaySpeakerBindingAndEndToEndTopologyNaming);
    RunTest("AudioStreamSubscriptionMaxActiveHwLatencyCompat", TestAudioStreamSubscriptionMaxActiveHwLatencyCompat);
    RunTest("DynamicRemoteSyncGroupBudgetAndQuantize", TestDynamicRemoteSyncGroupBudgetAndQuantize);
    RunTest("BuildSignedMediaProbeFrameRoundTripAndNonM2Open", TestBuildSignedMediaProbeFrameRoundTripAndNonM2Open);
    RunTest("HostNoMuteNormalizationAndCompat", TestHostNoMuteNormalizationAndCompat);
    RunTest("UnmuteOutputOnRouteConnectAndPreservedGuards", TestUnmuteOutputOnRouteConnectAndPreservedGuards);
    RunTest("MicSingleSourceRouteActivationAnd0x46Level", TestMicSingleSourceRouteActivationAnd0x46Level);
    RunTest("SelfWriteEchoGuardTransitionAndBluetoothWindow", TestSelfWriteEchoGuardTransitionAndBluetoothWindow);
    RunTest("BluetoothHeadsetGroupTableHfpFailoverAndRecovery", TestBluetoothHeadsetGroupTableHfpFailoverAndRecovery);
    RunTest("Level3VirtualBusRoleIsolationPolicyAndWal", TestLevel3VirtualBusRoleIsolationPolicyAndWal);
    RunTest("MicLevelEnvelopeAndStablePostBufferLatency", TestMicLevelEnvelopeAndStablePostBufferLatency);
    RunTest("Wave3AuditFixesMicTombstoneAndWiredStereoGuard", TestWave3AuditFixesMicTombstoneAndWiredStereoGuard);
    RunTest("AudioGlobalVolumeStepTargetHostIdCodecCompat", TestAudioGlobalVolumeStepTargetHostIdCodecCompat);
    RunTest("TargetedGlobalVolumeStepAndPhysicalTopologyFilter", TestTargetedGlobalVolumeStepAndPhysicalTopologyFilter);
    RunTest("AllMutedVolumeUpAutoUnmuteAndPerHostIsolation", TestAllMutedVolumeUpAutoUnmuteAndPerHostIsolation);
    RunTest("MinimalVolumeHudFormattingThrottleAndCrossHostGating", TestMinimalVolumeHudFormattingThrottleAndCrossHostGating);
    RunTest("Level1ToLevel3SilenceTransitionAndPendingHwVolumeGate", TestLevel1ToLevel3SilenceTransitionAndPendingHwVolumeGate);
    RunTest("WindowsLocalMultiOutputRustDGroupAndZeroUnderrun", TestWindowsLocalMultiOutputRustDGroupAndZeroUnderrun);
    RunTest("PureAec3SubscriptionNeverInflatesFanoutOrTriggersLevel3OrSyncGroup", TestPureAec3SubscriptionNeverInflatesFanoutOrTriggersLevel3OrSyncGroup);
    RunTest("PersonalHeadphoneReconnectRestoresUnmutedStateWithoutUnmutingSpeaker", TestPersonalHeadphoneReconnectRestoresUnmutedStateWithoutUnmutingSpeaker);
    RunTest("CollapsedMasterOutputSummaryCrossPlatformParity", TestCollapsedMasterOutputSummaryCrossPlatformParity);
    RunTest("ContainerIdBaseFilteringCrossSubsystem", TestContainerIdBaseFilteringCrossSubsystem);
    RunTest("DualZeroSerialXmi27b3NoSwapAcrossVariantsAndPermutations", TestDualZeroSerialXmi27b3NoSwapAcrossVariantsAndPermutations);
    RunTest("ExplicitTransportConflictBlockedAcrossAllPasses", TestExplicitTransportConflictBlockedAcrossAllPasses);
    RunTest("SameModelSamePortAmbiguousDisplaysAntiFalseHide", TestSameModelSamePortAmbiguousDisplaysAntiFalseHide);
    RunTest("Tier1bEdidEndiannessSinkDescAndMultiGpuLuidDisambiguation", TestTier1bEdidEndiannessSinkDescAndMultiGpuLuidDisambiguation);
    RunTest("AudioTopoBindDiagnosticReportSanitizationAndDeduperReset", TestAudioTopoBindDiagnosticReportSanitizationAndDeduperReset);

    std::cout << "Summary: " << g_passed << " passed, " << g_failed << " failed.\n";
    return (g_failed == 0) ? 0 : 1;
}
