#include "DdcProtocol.h"
#include "SystemDisplay.h"

#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
    void Expect(bool condition, std::string const& message)
    {
        if (!condition)
        {
            throw std::runtime_error(message);
        }
    }

    template <typename T>
    void ExpectEqual(T const& actual, T const& expected, std::string const& message = {})
    {
        if (!(actual == expected))
        {
            std::ostringstream oss;
            if (!message.empty())
            {
                oss << message << ": ";
            }
            oss << "value mismatch";
            throw std::runtime_error(oss.str());
        }
    }
} // namespace

int main()
{
    int total = 0;
    int failed = 0;

    auto check = [&](std::string const& name, auto&& body) {
        ++total;
        try
        {
            body();
            std::cout << "  ✓ " << name << "\n";
        }
        catch (std::exception const& ex)
        {
            ++failed;
            std::cerr << "  ✗ " << name << ": " << ex.what() << "\n";
        }
    };

    std::cout << "DdcProtocol & 3-Tier Display Control:\n";

    // MARK: - 1. VCP Value Normalization & Blind-Write Cache & Audio Mute

    check("VCP 0x10/0x62 归一化 (0..100 <-> 0..maxValue) 与 maxValue==0 保护", [] {
        // maxValue == 100
        ExpectEqual(DdcProtocol::NormalizeVcpToPercent(0, 100), 0, "0/100");
        ExpectEqual(DdcProtocol::NormalizeVcpToPercent(50, 100), 50, "50/100");
        ExpectEqual(DdcProtocol::NormalizeVcpToPercent(100, 100), 100, "100/100");
        ExpectEqual(DdcProtocol::NormalizeVcpToPercent(150, 100), 100, "越界应截断至 100");

        // maxValue == 255
        ExpectEqual(DdcProtocol::NormalizeVcpToPercent(0, 255), 0, "0/255");
        ExpectEqual(DdcProtocol::NormalizeVcpToPercent(128, 255), 50, "128/255 -> 50%");
        ExpectEqual(DdcProtocol::NormalizeVcpToPercent(255, 255), 100, "255/255");
        ExpectEqual(DdcProtocol::DenormalizePercentToVcp(50, 255), uint32_t(128), "50% -> 128/255");
        ExpectEqual(DdcProtocol::DenormalizePercentToVcp(100, 255), uint32_t(255), "100% -> 255/255");

        // maxValue == 60
        ExpectEqual(DdcProtocol::NormalizeVcpToPercent(30, 60), 50, "30/60 -> 50%");
        ExpectEqual(DdcProtocol::DenormalizePercentToVcp(25, 60), uint32_t(15), "25% -> 15/60");
        ExpectEqual(DdcProtocol::DenormalizePercentToVcp(-10, 60), uint32_t(0), "负百分比应截断为 0");
        ExpectEqual(DdcProtocol::DenormalizePercentToVcp(120, 60), uint32_t(60), "超 100% 应截断为 maxValue");

        // maxValue == 0 防除零
        ExpectEqual(DdcProtocol::NormalizeVcpToPercent(42, 0), 0, "maxValue==0 归一化安全返回 0");
        ExpectEqual(DdcProtocol::DenormalizePercentToVcp(50, 0), uint32_t(0), "maxValue==0 反归一化安全返回 0");
    });

    check("VCP 0x8D 硬件静音状态机与软件 Volume=0 缓存回退", [] {
        // 硬件支持 0x8D
        DdcProtocol::AudioMuteState hw{};
        hw.supportsVcpMute = true;
        hw.muted = false;
        hw.volumePercent = 45;
        hw.restoreVolumePercent = 45;

        auto m1 = DdcProtocol::ComputeToggleMute(hw, 100);
        ExpectEqual(m1.vcpCode, DdcProtocol::kVcpAudioMute, "硬件静音应发送 0x8D");
        ExpectEqual(m1.rawValue, DdcProtocol::kVcpMuteOn, "静音值应为 1");
        Expect(hw.muted && m1.resultingMuted, "状态应切换为 muted");
        ExpectEqual(hw.volumePercent, 45, "硬件静音不应破坏原音量读数");

        auto m2 = DdcProtocol::ComputeToggleMute(hw, 100);
        ExpectEqual(m2.vcpCode, DdcProtocol::kVcpAudioMute, "解除静音应发送 0x8D");
        ExpectEqual(m2.rawValue, DdcProtocol::kVcpMuteOff, "解除静音值应为 2");
        Expect(!hw.muted && !m2.resultingMuted, "状态应恢复为未静音");

        // 硬件不支持 0x8D：回退至软件 0x62 归零缓存
        DdcProtocol::AudioMuteState sw{};
        sw.supportsVcpMute = false;
        sw.muted = false;
        sw.volumePercent = 60;
        sw.restoreVolumePercent = 60;

        auto s1 = DdcProtocol::ComputeToggleMute(sw, 255);
        ExpectEqual(s1.vcpCode, DdcProtocol::kVcpSpeakerVolume, "软件回退应发送 0x62");
        ExpectEqual(s1.rawValue, uint32_t(0), "软件静音应写 0");
        Expect(sw.muted && sw.volumePercent == 0, "软件静音后当前音量应为 0");
        ExpectEqual(sw.restoreVolumePercent, 60, "软件静音应记住静音前音量 60");

        auto s2 = DdcProtocol::ComputeToggleMute(sw, 255);
        ExpectEqual(s2.vcpCode, DdcProtocol::kVcpSpeakerVolume, "软件解除静音应发送 0x62");
        ExpectEqual(s2.rawValue, DdcProtocol::DenormalizePercentToVcp(60, 255), "软件解除静音应还原至原音量");
        Expect(!sw.muted && sw.volumePercent == 60, "恢复后音量应回到 60");

        // 直接调高音量时自动解除静音
        DdcProtocol::ComputeToggleMute(sw, 100);
        Expect(sw.muted, "再次静音");
        DdcProtocol::ApplyVolumePercentToMuteState(sw, 35);
        Expect(!sw.muted && sw.volumePercent == 35 && sw.restoreVolumePercent == 35, "调高音量应同步解除静音并刷新记忆值");
    });

    check("VcpFeatureCache：盲写本地缓存降级（写专属固件兼容）", [] {
        DdcProtocol::VcpFeatureCache cache{};
        cache.RecordReadFailure(/*declaredInCapabilities=*/true, /*seedPercent=*/72);
        Expect(cache.supported && !cache.readSupported && cache.writeOnlyBlindFallback, "Capabilities 声明且读失败时进入盲写模式");
        ExpectEqual(cache.cachedPercent, 72, "应沿用配置种子亮度 72");

        cache.RecordWriteSuccess(85);
        Expect(cache.supported && cache.writeOnlyBlindFallback && cache.hasValue, "盲写成功后维持有效控制状态");
        ExpectEqual(cache.cachedPercent, 85, "盲写成功应更新本地缓存值");

        // 即使未声明 Capabilities，只要 SetVCPFeature 成功仍可激活盲写模式
        DdcProtocol::VcpFeatureCache blindOnly{};
        blindOnly.RecordReadFailure(false);
        Expect(!blindOnly.supported, "未声明且读失败初始不启用");
        blindOnly.RecordWriteSuccess(40);
        Expect(blindOnly.supported && blindOnly.writeOnlyBlindFallback && blindOnly.cachedPercent == 40, "SetVCP 成功自动激活盲写本地缓存");

        // 读接口恢复时自动退出盲写降级
        blindOnly.RecordReadSuccess(128, 255);
        Expect(blindOnly.readSupported && !blindOnly.writeOnlyBlindFallback && blindOnly.cachedPercent == 50, "读成功应恢复正常模式");
    });

    // MARK: - 2. MCCS Capabilities 60(...) Parsing, EDID Presets, Custom Ports & Anchoring

    check("MCCS Capabilities 解析：完整串、嵌套括号、小写/0x 令牌与残缺容错", [] {
        std::string const dellCaps =
            "(prot(monitor)type(LCD)model(DELL U2723QE)"
            "cmds(01 02 03 07 0C E3 F3)"
            "vcp(02 04 10 12 14(05 08(01 02) 0B 0C) 60(0F 10 11 12 1B) 62 8D(01 02) D6(01 04 05))"
            "mswhql(1))";
        auto parsed = DdcProtocol::ParseCapabilities(dellCaps);
        Expect(parsed.SupportsVcp(0x10), "应识别 0x10 亮度");
        Expect(parsed.SupportsVcp(0x62), "应识别 0x62 音量");
        Expect(parsed.SupportsVcp(0x8D), "应识别 0x8D 静音");
        Expect(parsed.SupportsVcp(0x60), "应识别 0x60 输入源");
        ExpectEqual(parsed.inputSourceCodes, std::vector<uint8_t>({ 0x0F, 0x10, 0x11, 0x12, 0x1B }), "60(...) 端口列表精确解析");
        ExpectEqual(parsed.muteValues, std::vector<uint8_t>({ 0x01, 0x02 }), "8D(...) 静音枚举解析");

        // 残缺/截断字符串 + 大小写混合 + 重复去重
        std::string const partialCaps = "VCP(10 60(0f 11 0F 0x12 1b";
        auto partial = DdcProtocol::ParseCapabilities(partialCaps);
        Expect(partial.SupportsVcp(0x10), "截断串仍应识别 0x10");
        ExpectEqual(partial.inputSourceCodes, std::vector<uint8_t>({ 0x0F, 0x11, 0x12, 0x1B }), "残缺 60(...) 应容错去重");

        // 无 vcp 或空 60()
        Expect(DdcProtocol::ParseCapabilitiesInputCodes("(prot(monitor)vcp(10 60() 62))").empty(), "空 60() 返回空");
        Expect(DdcProtocol::ParseCapabilitiesInputCodes("malformed garbage").empty(), "非法串返回空");
    });

    check("EDID 厂商端口预设、用户自定义端口覆写/追加与本机端口锚定", [] {
        // LG 预设含 0xD0 USB-C
        auto lgPresets = DdcProtocol::VendorPresetInputPorts(L"GSM5B9F");
        bool hasLgUsbc = false;
        for (auto const& p : lgPresets)
        {
            if (p.code == 0xD0 && p.label == L"USB-C") hasLgUsbc = true;
        }
        Expect(hasLgUsbc, "LG EDID 预设应包含 0xD0 -> USB-C");

        // Capabilities 非空时优先用 Capabilities，合并自定义端口覆写 + 追加 + 锚定本机端口
        std::vector<uint8_t> capsInputs = { 0x0F, 0x11, 0x12 };
        std::vector<DdcProtocol::CustomInputPort> customPorts = {
            { 0x11, "MacBook Pro" },
            { 0x1B, "Thunderbolt" },
        };
        std::optional<uint8_t> anchored;
        Expect(!DdcProtocol::AnchorLocalInputCode(anchored, 0x00), "0x00 非法端口不得锚定");
        Expect(!DdcProtocol::AnchorLocalInputCode(anchored, 0xFF), "0xFF 非法端口不得锚定");
        Expect(DdcProtocol::AnchorLocalInputCode(anchored, 0x010F), "低字节 0x0F 应锚定为 DP 1");
        ExpectEqual(anchored, std::optional<uint8_t>(0x0F), "锚定端口码应为 0x0F");

        auto resolved = DdcProtocol::BuildResolvedInputPorts(capsInputs, L"DEL421A", customPorts, anchored);
        ExpectEqual(resolved.size(), size_t(4), "3 个 Capabilities + 1 个新增自定义端口 = 4");
        Expect(resolved[0].code == 0x0F && resolved[0].isLocalAnchored, "0x0F 应标记本机锚定");
        Expect(resolved[1].code == 0x11 && resolved[1].label == L"MacBook Pro" && resolved[1].isCustom, "自定义名称应覆写 0x11");
        Expect(resolved[3].code == 0x1B && resolved[3].label == L"Thunderbolt" && resolved[3].isCustom, "自定义端口 0x1B 应追加");

        // Capabilities 为空时回退厂商预设，且若锚定端口不在列表中自动补入
        auto fallbackResolved = DdcProtocol::BuildResolvedInputPorts({}, L"AOC2790", {}, uint8_t(0x1B));
        bool foundAnchored = false;
        for (auto const& p : fallbackResolved)
        {
            if (p.code == 0x1B && p.isLocalAnchored) foundAnchored = true;
        }
        Expect(foundAnchored, "未在预设中的锚定端口应自动补入并标记");

        // ParseInputCodeString（与 macOS 统一：0x 前缀/含 A-F 按十六进制，纯数字按十进制）
        ExpectEqual(DdcProtocol::ParseInputCodeString(" 0x1B "), std::optional<uint16_t>(0x1B), "解析 0x1B");
        ExpectEqual(DdcProtocol::ParseInputCodeString("27"), std::optional<uint16_t>(27), "纯数字 27 按十进制解析等于 0x1B");
        ExpectEqual(DdcProtocol::ParseInputCodeString("0f"), std::optional<uint16_t>(0x0F), "解析 0f");
        ExpectEqual(DdcProtocol::ParseInputCodeString("0x0F01"), std::optional<uint16_t>(0x0F01), "解析 16-bit 0x0F01");
        Expect(!DdcProtocol::ParseInputCodeString("0x00").has_value(), "拒绝 0x00");
        Expect(!DdcProtocol::ParseInputCodeString("0xFF").has_value(), "拒绝 0xFF");
        Expect(!DdcProtocol::ParseInputCodeString("0xFFFF").has_value(), "拒绝 0xFFFF");
        Expect(!DdcProtocol::ParseInputCodeString("ZZ").has_value(), "拒绝非法十六进制");
    });

    check("16-bit / 0xF4 DdcInputPortSpec 解析、kVcpContrast=0x12 与端口学习候选构建", [] {
        ExpectEqual(DdcProtocol::kVcpContrast, uint8_t(0x12), "VCP 对比度功能码应为 0x12");
        ExpectEqual(DdcProtocol::kVcpLgInputSource, uint8_t(0xF4), "LG 专有切源功能码应为 0xF4");

        // "27" 与 "0x1B" 解析完全一致
        auto dec27 = DdcProtocol::ParseInputCodeString("27");
        auto hex1b = DdcProtocol::ParseInputCodeString("0x1B");
        Expect(dec27.has_value() && hex1b.has_value() && *dec27 == *hex1b && *dec27 == 27u,
            "\"27\" 与 \"0x1B\" 必须一致解析为 27");

        // 16-bit 高位码
        auto dell16 = DdcProtocol::ParseInputPortSpecString("0x0F01");
        Expect(dell16.has_value(), "0x0F01 应解析成功");
        ExpectEqual(dell16->vcpOpcode, DdcProtocol::kVcpInputSource, "默认 opcode 为 0x60");
        ExpectEqual(dell16->value, uint16_t(0x0F01), "16-bit value 应为 0x0F01");
        ExpectEqual(dell16->FormatCodeString(), std::string("0x0F01"), "16-bit 格式化为 4 位十六进制");

        // LG 0xF4 专有二元组
        auto lgF4 = DdcProtocol::ParseInputPortSpecString(" 0xF4 : 0x0090 ");
        Expect(lgF4.has_value(), "0xF4:0x0090 应解析成功");
        ExpectEqual(lgF4->vcpOpcode, uint8_t(0xF4), "opcode 应为 0xF4");
        ExpectEqual(lgF4->value, uint16_t(0x0090), "value 应为 0x0090");
        ExpectEqual(lgF4->FormatCodeString(), std::string("0xF4:0x90"), "非 0x60 应输出 opcode:value");

        auto lgF4Dec = DdcProtocol::ParseInputPortSpecString("244:144");
        Expect(lgF4Dec.has_value() && *lgF4Dec == *lgF4, "十进制 244:144 应等价于 0xF4:0x0090");

        // 非法输入拦截
        Expect(!DdcProtocol::ParseInputPortSpecString("0x00:0x11").has_value(), "opcode=0 非法");
        Expect(!DdcProtocol::ParseInputPortSpecString("0x100:0x11").has_value(), "opcode>0xFF 非法");
        Expect(!DdcProtocol::ParseInputPortSpecString("0xF4:0x0000").has_value(), "value=0 非法");
        Expect(!DdcProtocol::ParseInputPortSpecString("0xF4:0xFFFF").has_value(), "value=0xFFFF 非法");
        Expect(!DdcProtocol::ParseInputPortSpecString("0xF4:0x90:0x01").has_value(), "多冒号非法");

        // Capabilities 16-bit + 0x12 对比度解析
        auto caps16 = DdcProtocol::ParseCapabilities("(prot(monitor)vcp(10 12 60(0F 0F01 1B)))");
        Expect(caps16.SupportsContrast(), "应识别 VCP 0x12 对比度");
        ExpectEqual(caps16.inputSourceCodes, std::vector<uint8_t>({ 0x0F, 0x1B }), "8-bit 兼容列表仅含 <=0xFF 码");
        ExpectEqual(caps16.inputSourceCodes16, std::vector<uint16_t>({ 0x0F, 0x0F01, 0x1B }), "16-bit 列表保留完整 0x0F01");

        // 0xF4 自定义口不与 0x60 同值口冲突
        std::vector<DdcProtocol::CustomInputPort> mixedCustom = {
            DdcProtocol::CustomInputPort::FromSpec(DdcProtocol::DdcInputPortSpec::Proprietary(0xF4, 0x0090), "LG HDMI 1"),
            DdcProtocol::CustomInputPort::FromSpec(DdcProtocol::DdcInputPortSpec::Standard(0x0090), "Std 0x90"),
        };
        auto resolved16 = DdcProtocol::BuildResolvedInputPorts16(
            { 0x0F, 0x0F01 }, L"GSM5B9F", mixedCustom, DdcProtocol::DdcInputPortSpec::Standard(0x0F01));
        ExpectEqual(resolved16.size(), size_t(4), "2 个 Caps + 2 个不同 opcode 自定义口 = 4");
        Expect(resolved16[1].code == 0x0F01 && resolved16[1].isLocalAnchored, "16-bit 0x0F01 应正确标记本机锚定");
        Expect(resolved16[2].vcpOpcode == 0xF4 && resolved16[2].code == 0x0090, "保留 0xF4 专有端口");
        Expect(resolved16[3].vcpOpcode == 0x60 && resolved16[3].code == 0x0090, "保留 0x60 同数值端口且不冲突");

        // 端口学习候选列表：LG 自动含 0xF4 专有候选 + excludeAnchoredLocal 生效
        auto lgCandidates = DdcProtocol::BuildInputLearningCandidates(
            L"GSM5B9F",
            { 0x0F, 0x11 },
            mixedCustom,
            DdcProtocol::DdcInputPortSpec::Standard(0x0F),
            /*excludeAnchoredLocal=*/true);
        bool hasLgF4Candidate = false;
        bool hasAnchored0F = false;
        for (auto const& c : lgCandidates)
        {
            if (c.spec == DdcProtocol::DdcInputPortSpec::Proprietary(0xF4, 0x0090) && c.isProprietary)
            {
                hasLgF4Candidate = true;
            }
            if (c.spec == DdcProtocol::DdcInputPortSpec::Standard(0x0F))
            {
                hasAnchored0F = true;
            }
        }
        Expect(hasLgF4Candidate, "LG 学习候选列表应包含 0xF4 专有端口");
        Expect(!hasAnchored0F, "excludeAnchoredLocal=true 应排除当前已锚定端口 0x0F");
    });

    check("克隆模式多句柄广播写入策略：全量广播不短路、任一成功即成功、全败才触发重解析", [] {
        std::vector<int> handles = { 1, 2, 3 };
        std::vector<int> visited;

        // 第 1 个失败、第 2 个成功、第 3 个失败 -> 仍须访问全部 3 个句柄，且判定 AnySucceeded
        auto partial = DdcProtocol::BroadcastVcpWrite(handles, [&](int h) {
            visited.push_back(h);
            return h == 2;
        });
        ExpectEqual(visited, std::vector<int>({ 1, 2, 3 }), "克隆模式必须向全部 PHYSICAL_MONITOR 广播而不短路");
        ExpectEqual(partial.attempted, size_t(3), "尝试次数应为 3");
        ExpectEqual(partial.succeeded, size_t(1), "成功次数应为 1");
        Expect(partial.AnySucceeded() && !partial.AllFailed(), "任意一个成功即视为写入成功");

        // 全部失败 -> AllFailed() 为 true，通知上层触发重解析重试
        auto allFail = DdcProtocol::BroadcastVcpWrite(handles, [](int) { return false; });
        Expect(!allFail.AnySucceeded() && allFail.AllFailed(), "全部失败应返回 AllFailed");
    });

    check("ExternalDisplayPref JSON 往返序列化与容错", [] {
        std::vector<DdcProtocol::ExternalDisplayPref> input;
        DdcProtocol::ExternalDisplayPref p1;
        p1.displayKey = "\\\\?\\DISPLAY#DELA1B2#5&1234&0&UID256#{e6f07b5f}";
        p1.edidHardwareId = "DELA1B2";
        p1.captureVolumeKeys = true;
        p1.forceSoftwareGamma = false;
        p1.cachedBrightness = 68;
        p1.cachedVolume = 42;
        p1.anchoredLocalInputCode = 0x0F;
        p1.customInputPorts = { { 0x11, "Mac Studio" }, { 0x1B, "USB-C Dock" } };
        input.push_back(p1);

        DdcProtocol::ExternalDisplayPref p2;
        p2.displayKey = "\\\\?\\DISPLAY#XMI27B2#5&9999&0&UID512#{e6f07b5f}";
        p2.edidHardwareId = "XMI27B2";
        p2.captureVolumeKeys = false;
        p2.forceSoftwareGamma = true;
        p2.cachedBrightness = 80;
        p2.cachedVolume = 50;
        input.push_back(p2);

        std::string encoded = DdcProtocol::SerializeExternalDisplayPrefsJson(input);
        auto decoded = DdcProtocol::DeserializeExternalDisplayPrefsJson(encoded);
        Expect(decoded.has_value(), "JSON 反序列化应成功");
        ExpectEqual(*decoded, input, "反序列化结果必须与原数据完全一致");
        Expect(!DdcProtocol::DeserializeExternalDisplayPrefsJson("{broken").has_value(), "损坏 JSON 应安全返回 nullopt");

        // 旧版单字节 JSON（不含 vcpOpcode 字段）向后兼容反序列化，缺省 vcpOpcode=0x60
        std::string const legacyJson =
            "[{\"displayKey\":\"LEGACY_KEY\",\"edidHardwareId\":\"DEL421A\","
            "\"captureVolumeKeys\":false,\"forceSoftwareGamma\":false,"
            "\"cachedBrightness\":75,\"cachedVolume\":30,\"anchoredLocalInputCode\":17,"
            "\"customInputPorts\":[{\"code\":27,\"label\":\"Old USB-C\"}]}]";
        auto legacyDecoded = DdcProtocol::DeserializeExternalDisplayPrefsJson(legacyJson);
        Expect(legacyDecoded.has_value() && legacyDecoded->size() == 1, "旧版单字节 JSON 必须 100% 兼容反序列化");
        ExpectEqual((*legacyDecoded)[0].anchoredLocalInputCode, std::optional<uint16_t>(17), "旧版 anchoredLocalInputCode 兼容");
        ExpectEqual((*legacyDecoded)[0].customInputPorts.size(), size_t(1), "旧版 customInputPorts 兼容");
        ExpectEqual((*legacyDecoded)[0].customInputPorts[0].code, uint16_t(27), "旧版 code=27");
        ExpectEqual((*legacyDecoded)[0].customInputPorts[0].vcpOpcode, DdcProtocol::kVcpInputSource, "缺省 vcpOpcode 必须为 0x60");

        // 新版 16-bit + 0xF4 专有端口 JSON 往返
        DdcProtocol::ExternalDisplayPref p3;
        p3.displayKey = "LG_ULTRA";
        p3.edidHardwareId = "GSM5B9F";
        p3.anchoredLocalInputCode = 0x0F01;
        p3.customInputPorts = {
            DdcProtocol::CustomInputPort::FromSpec(DdcProtocol::DdcInputPortSpec::Proprietary(0xF4, 0x0090), "LG HDMI 1"),
            DdcProtocol::CustomInputPort::FromSpec(DdcProtocol::DdcInputPortSpec::Standard(0x0F01), "Dell 16-bit"),
        };
        auto enc3 = DdcProtocol::SerializeExternalDisplayPrefsJson({ p3 });
        Expect(enc3.find("\"vcpOpcode\":244") != std::string::npos, "非 0x60 端口应序列化 vcpOpcode");
        auto dec3 = DdcProtocol::DeserializeExternalDisplayPrefsJson(enc3);
        Expect(dec3.has_value() && dec3->size() == 1 && (*dec3)[0] == p3, "16-bit 与 0xF4 配置 JSON 必须无损往返");
    });

    // MARK: - 3. Coalescing Queue & 50ms Pacing State Machine

    check("VcpWriteCoalescer：同键最新值覆盖合并、>= 50ms 节拍强制与多屏独立队列", [] {
        DdcProtocol::VcpWriteCoalescer q(50);
        std::wstring const monA = L"DISPLAY_A";
        std::wstring const monB = L"DISPLAY_B";

        // 连续 4 次亮度拖动写入：必须覆盖合并为单条最新值
        q.Enqueue(monA, DdcProtocol::kVcpBrightness, 20, 100);
        q.Enqueue(monA, DdcProtocol::kVcpBrightness, 35, 105);
        q.Enqueue(monA, DdcProtocol::kVcpBrightness, 60, 110);
        q.Enqueue(monA, DdcProtocol::kVcpBrightness, 75, 115);
        ExpectEqual(q.PendingCount(monA), size_t(1), "同显示器同 VCP 应合并为 1 条");

        // 同显示器再入队不同 VCP（音量）：队列长度为 2
        q.Enqueue(monA, DdcProtocol::kVcpSpeakerVolume, 40, 116);
        ExpectEqual(q.PendingCount(monA), size_t(2), "不同 VCP 码分别保留");

        // 首次出队无需等待
        ExpectEqual(q.NextDelayMs(monA, 120), std::optional<uint64_t>(0), "首次写入立即就绪");
        auto first = q.TryPopReady(monA, 120);
        Expect(first.has_value() && first->vcpCode == DdcProtocol::kVcpBrightness && first->rawValue == 75,
            "首条应弹出合并后的最新亮度值 75");

        // 距离上次写入 30ms (< 50ms)：必须节流拦截，NextDelayMs == 20
        Expect(!q.TryPopReady(monA, 150).has_value(), "30ms 间隔不得放行下一条写");
        ExpectEqual(q.NextDelayMs(monA, 150), std::optional<uint64_t>(20), "剩余等待时间应为 20ms");

        // 另一台显示器 monB 完全独立，立即可发不受 monA 节流影响
        q.Enqueue(monB, DdcProtocol::kVcpBrightness, 90, 150);
        auto bJob = q.TryPopReady(monB, 150);
        Expect(bJob.has_value() && bJob->rawValue == 90, "monB 不应被 monA 节拍阻塞");

        // 满 50ms（120 + 50 = 170）：monA 放行音量写入
        ExpectEqual(q.NextDelayMs(monA, 170), std::optional<uint64_t>(0), "满 50ms 立即就绪");
        auto second = q.TryPopReady(monA, 170);
        Expect(second.has_value() && second->vcpCode == DdcProtocol::kVcpSpeakerVolume && second->rawValue == 40,
            "满 50ms 后应弹出音量写任务");
        Expect(!q.HasPending(monA), "全部出队后队列应为空");
        Expect(!q.NextDelayMs(monA, 200).has_value(), "空队列 NextDelayMs 应返回 nullopt");
    });

    // MARK: - 4. 3-Tier Backend Classification & SoftwareGamma Ramp Math

    check("3 级后端判定 (None / Smart / Ddc / SoftwareGamma) 与强制软件调光覆盖", [] {
        auto builtin = SystemDisplay::DisplayInfo::FromHardware(
            L"\\\\?\\DISPLAY#AUO1234#4&1111&0&UID1#{e6f07b5f}", L"\\\\.\\DISPLAY0", L"Built-in",
            true, true, 2560, 1600, 120, 0, { 0, 0, 2560, 1600 });
        auto smart27u = SystemDisplay::DisplayInfo::FromHardware(
            L"\\\\?\\DISPLAY#XMI27B3#5&2222&0&UID4352#{e6f07b5f}", L"\\\\.\\DISPLAY1", L"Redmi G Pro 27U",
            false, false, 3840, 2160, 160, 0, { 2560, 0, 6400, 2160 });
        auto dellExt = SystemDisplay::DisplayInfo::FromHardware(
            L"\\\\?\\DISPLAY#DELA1B2#5&3333&0&UID256#{e6f07b5f}", L"\\\\.\\DISPLAY2", L"DELL U2723QE",
            false, false, 3840, 2160, 60, 0, { 6400, 0, 10240, 2160 });

        ExpectEqual(SystemDisplay::ClassifyDisplayBackend(builtin, true, false),
            SystemDisplay::DisplayBackendKind::None, "内置屏必须归类为 None");
        ExpectEqual(SystemDisplay::ClassifyDisplayBackend(smart27u, true, true),
            SystemDisplay::DisplayBackendKind::Smart, "白名单智能屏始终保持 Tier 1 Smart");
        ExpectEqual(SystemDisplay::ClassifyDisplayBackend(dellExt, true, false),
            SystemDisplay::DisplayBackendKind::Ddc, "支持 DDC 的外接屏归类为 Tier 2 Ddc");
        ExpectEqual(SystemDisplay::ClassifyDisplayBackend(dellExt, false, false),
            SystemDisplay::DisplayBackendKind::SoftwareGamma, "不支持 DDC 的外接屏降级为 Tier 3 SoftwareGamma");
        ExpectEqual(SystemDisplay::ClassifyDisplayBackend(dellExt, true, true),
            SystemDisplay::DisplayBackendKind::SoftwareGamma, "用户勾选强制软件调光时切至 SoftwareGamma");
    });

    check("SoftwareGamma 0..100 GammaRamp 曲线单调性、软熄屏纯黑与 100% 精确基线还原", [] {
        // 构造带模拟 ICC 校色偏移的非单位基线 LUT
        auto baseline = SystemDisplay::BuildIdentityGammaRamp();
        for (size_t i = 1; i < 256; ++i)
        {
            baseline[0][i] = static_cast<uint16_t>(std::min<uint32_t>(65535u, baseline[0][i] + 120u));
            baseline[2][i] = static_cast<uint16_t>(baseline[2][i] > 180u ? baseline[2][i] - 180u : 0u);
        }

        // 100% 非熄屏：必须逐元素精确还原 baseline（零 ICC 校色丢失）
        auto at100 = SystemDisplay::ScaleGammaRamp(baseline, 100, /*blanked=*/false);
        Expect(at100 == baseline, "100% 亮度必须逐字节精确还原原始基线 LUT");

        // 软熄屏 blanked == true：全 0 纯黑
        auto blanked = SystemDisplay::ScaleGammaRamp(baseline, 80, /*blanked=*/true);
        for (size_t c = 0; c < 3; ++c)
        {
            for (size_t i = 0; i < 256; ++i)
            {
                ExpectEqual(blanked[c][i], uint16_t(0), "软熄屏 Gamma 必须全为 0");
            }
        }

        // 0..100 严格单调递增，且 0% 保持最低安全可见下限 (> 0)
        auto at0 = SystemDisplay::ScaleGammaRamp(baseline, 0, false);
        auto at25 = SystemDisplay::ScaleGammaRamp(baseline, 25, false);
        auto at50 = SystemDisplay::ScaleGammaRamp(baseline, 50, false);
        auto at75 = SystemDisplay::ScaleGammaRamp(baseline, 75, false);
        Expect(at0[1][255] > 0 && at0[1][255] < at25[1][255], "0% 应保留最低安全可见亮度且低于 25%");
        Expect(at25[1][255] < at50[1][255] && at50[1][255] < at75[1][255] && at75[1][255] < at100[1][255],
            "25% < 50% < 75% < 100% 严格单调递增");

        // 检查全范围 0..100 缩放因子单调性
        double prevFactor = -1.0;
        for (int p = 0; p <= 100; ++p)
        {
            double f = SystemDisplay::SoftwareGammaScaleFactor(p);
            Expect(f > prevFactor, "SoftwareGammaScaleFactor 必须严格单调递增");
            prevFactor = f;
        }
        ExpectEqual(SystemDisplay::SoftwareGammaScaleFactor(100), 1.0, "100% 缩放因子必须精确等于 1.0");
    });

    std::cout << "\n结果: " << (total - failed) << "/" << total << " 通过\n";
    return failed == 0 ? 0 : 1;
}
