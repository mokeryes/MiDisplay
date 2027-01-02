#include "../AudioMixerEngine.h"
#include "../BleProtocol.h"
#include "../Config.h"
#include "../Device.h"
#include "../FirewallHelper.h"
#include "../PortHostSync.h"

#include <cstdint>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{
    struct TestRunner
    {
        int passed{ 0 };
        bool verbose{ true };

        void Check(bool condition, std::string const& message)
        {
            if (!condition)
            {
                throw std::runtime_error(message);
            }
        }

        template <typename Fn>
        void Case(char const* name, Fn&& fn)
        {
            fn();
            ++passed;
            if (verbose)
            {
                std::cout << "  [PASS] " << name << '\n';
            }
        }
    };

    void TestUuidsAndDeviceShortId(TestRunner& t)
    {
        t.Case("Service / Command / State Notify UUID 常量与小端广播字节", [&] {
            t.Check(BleProtocol::kServiceUuid == "7E3A0001-9B4C-4F12-A8D5-6C1E2B3A4D00", "Service UUID");
            t.Check(BleProtocol::kCommandWriteUuid == "7E3A0002-9B4C-4F12-A8D5-6C1E2B3A4D00", "Command UUID");
            t.Check(BleProtocol::kStateNotifyUuid == "7E3A0003-9B4C-4F12-A8D5-6C1E2B3A4D00", "State Notify UUID");
            t.Check(BleProtocol::kServiceUuidWireLe.front() == 0x00 && BleProtocol::kServiceUuidWireLe.back() == 0x7E,
                "128-bit UUID little-endian wire order");
        });

        t.Case("8 位十六进制设备短 ID 规范化、格式化与 4 字节解码", [&] {
            t.Check(BleProtocol::NormalizeDeviceId("a3f9-1c02") == "A3F91C02", "Normalize hyphenated ID");
            t.Check(BleProtocol::NormalizeDeviceId(" 00ab:cdEF \n") == "00ABCDEF", "Normalize colon/whitespace ID");
            t.Check(!BleProtocol::NormalizeDeviceId("short").has_value(), "Reject short ID");
            t.Check(!BleProtocol::NormalizeDeviceId("A3F91C02FF").has_value(), "Reject oversized ID");
            t.Check(!BleProtocol::NormalizeDeviceId("ZZZZ1234").has_value(), "Reject non-hex ID");
            t.Check(BleProtocol::FormatDeviceId("a3f91c02") == "A3F9-1C02", "Format 8-hex ID");

            std::vector<uint8_t> raw4 = { 0xA3, 0xF9, 0x1C, 0x02 };
            t.Check(BleProtocol::DecodeDeviceId(raw4) == "A3F91C02", "Decode 4-byte device ID");
            std::vector<uint8_t> raw2 = { 0x01, 0x02 };
            t.Check(!BleProtocol::DecodeDeviceId(raw2).has_value(), "Reject non-4-byte device ID");
        });

        t.Case("BLE 广播 AD Section ServiceUUID 识别与 ScanResponse 0x21 短 ID 提取", [&] {
            std::vector<uint8_t> uuidList(BleProtocol::kServiceUuidWireLe.begin(), BleProtocol::kServiceUuidWireLe.end());
            t.Check(BleProtocol::AdSectionContainsMonitorService(
                BleProtocol::kAdTypeCompleteUuids128, uuidList.data(), uuidList.size()),
                "Detect complete 128-bit service UUID list");

            std::vector<uint8_t> serviceData20 = uuidList;
            serviceData20.push_back(0xCB);
            serviceData20.push_back(0x4E);
            serviceData20.push_back(0x64);
            serviceData20.push_back(0xFF);

            t.Check(BleProtocol::AdSectionContainsMonitorService(
                BleProtocol::kAdTypeServiceData128, serviceData20.data(), serviceData20.size()),
                "Detect monitor service in 0x21 Service Data");
            t.Check(BleProtocol::ExtractDeviceIdFromAdSection(
                BleProtocol::kAdTypeServiceData128, serviceData20.data(), serviceData20.size()) == "CB4E64FF",
                "Extract 8-char deviceId from 0x21 Service Data");

            // 不同 Service UUID 的 0x21 数据应被忽略
            auto wrongUuid = serviceData20;
            wrongUuid[15] = 0x00;
            t.Check(!BleProtocol::ExtractDeviceIdFromAdSection(
                BleProtocol::kAdTypeServiceData128, wrongUuid.data(), wrongUuid.size()).has_value(),
                "Ignore unrelated 128-bit Service Data");

            // 厂商数据扩展兼容同样可解析
            t.Check(BleProtocol::ExtractDeviceIdFromAdSection(
                BleProtocol::kAdTypeManufacturerData, serviceData20.data(), serviceData20.size()) == "CB4E64FF",
                "Extract deviceId from 20-byte manufacturer payload");
        });

        t.Case("蓝牙地址编解码与主广播包/扫描响应包无损合并", [&] {
            auto parsed = BleProtocol::ParseBluetoothAddress("aa:11:bb:22:cc:33");
            t.Check(parsed.has_value() && *parsed == 0xAA11BB22CC33ULL, "Parse colon MAC");
            t.Check(BleProtocol::FormatBluetoothAddress(*parsed) == "AA:11:BB:22:CC:33", "Format MAC");
            t.Check(BleProtocol::ParseBluetoothAddress("AA-11-BB-22-CC-33") == 0xAA11BB22CC33ULL, "Parse hyphen MAC");
            t.Check(!BleProtocol::ParseBluetoothAddress("00:00:00:00:00:00").has_value(), "Reject zero MAC");
            t.Check(!BleProtocol::ParseBluetoothAddress("not-a-mac").has_value(), "Reject invalid MAC");

            // 模拟先收到携带短 ID 的扫描响应，后收到不含短 ID 的普通广播包，短 ID 不得丢失
            BleProtocol::DiscoveredBleDevice scanResp{
                0xAA11BB22CC33ULL, "6834a8e9", "", -59, 100
            };
            auto first = scanResp.MergedOver(nullptr);
            t.Check(first.deviceId == "6834A8E9", "Normalized ID from scan response");
            t.Check(first.DisplayName() == "Redmi G Pro 27U", "Fallback display name");

            BleProtocol::DiscoveredBleDevice primaryAdv{
                0xAA11BB22CC33ULL, std::nullopt, "MonitorSwitchBLE", 127, 200
            };
            auto merged = primaryAdv.MergedOver(&first);
            t.Check(merged.deviceId == "6834A8E9", "Preserve deviceId across primary advertisement without ID");
            t.Check(merged.rssi == -99, "Normalize RSSI 127 sentinel to -99 dBm");
            t.Check(merged.DisplayName() == "MonitorSwitchBLE", "Update non-empty local name");

            // 不同蓝牙地址不得串用短 ID
            BleProtocol::DiscoveredBleDevice otherDev{
                0x112233445566ULL, std::nullopt, "", -70, 300
            };
            t.Check(!otherDev.MergedOver(&merged).deviceId.has_value(), "Do not leak ID across different addresses");
        });
    }

    void TestCommandsAndLineBuffer(TestRunner& t)
    {
        t.Case("编码全部 7 条控制指令并校验 Token 1..113 字节及控制字符边界", [&] {
            t.Check(BleProtocol::Command::Auth("令牌 ' \"").Encode() == "AUTH 令牌 ' \"\n", "Encode UTF-8 AUTH");
            t.Check(BleProtocol::Command::State().Encode() == "STATE\n", "Encode STATE");
            t.Check(BleProtocol::Command::Source(29).Encode() == "SOURCE 29\n", "Encode SOURCE 29 (DP)");
            t.Check(BleProtocol::Command::Source(23).Encode() == "SOURCE 23\n", "Encode SOURCE 23 (HDMI 1)");
            t.Check(BleProtocol::Command::Source(24).Encode() == "SOURCE 24\n", "Encode SOURCE 24 (HDMI 2)");
            t.Check(BleProtocol::Command::Source(30).Encode() == "SOURCE 30\n", "Encode SOURCE 30 (USB-C)");
            t.Check(BleProtocol::Command::Backlight(1).Encode() == "BACKLIGHT 1\n", "Encode BACKLIGHT min");
            t.Check(BleProtocol::Command::Backlight(100).Encode() == "BACKLIGHT 100\n", "Encode BACKLIGHT max");
            t.Check(BleProtocol::Command::Volume(0).Encode() == "VOLUME 0\n", "Encode VOLUME min");
            t.Check(BleProtocol::Command::Volume(40).Encode() == "VOLUME 40\n", "Encode VOLUME default silent");
            t.Check(BleProtocol::Command::Volume(40, false).Encode() == "VOLUME 40\n", "Encode VOLUME showOsd=false");
            t.Check(BleProtocol::Command::Volume(40, true).Encode() == "VOLUME 40 1\n", "Encode VOLUME showOsd=true");
            t.Check(BleProtocol::Command::Volume(100).Encode() == "VOLUME 100\n", "Encode VOLUME max");
            t.Check(BleProtocol::Command::Volume(100, true).Encode() == "VOLUME 100 1\n", "Encode VOLUME max showOsd=true");
            t.Check(BleProtocol::Command::Mute().Encode() == "MUTE\n", "Encode MUTE default silent");
            t.Check(BleProtocol::Command::Mute(false).Encode() == "MUTE\n", "Encode MUTE showOsd=false");
            t.Check(BleProtocol::Command::Mute(true).Encode() == "MUTE 1\n", "Encode MUTE showOsd=true");
            t.Check(BleProtocol::encodeVolume(40) == "VOLUME 40\n", "encodeVolume default silent");
            t.Check(BleProtocol::encodeVolume(40, false) == "VOLUME 40\n", "encodeVolume showOsd=false");
            t.Check(BleProtocol::encodeVolume(40, true) == "VOLUME 40 1\n", "encodeVolume showOsd=true");
            t.Check(BleProtocol::encodeMute() == "MUTE\n", "encodeMute default silent");
            t.Check(BleProtocol::encodeMute(false) == "MUTE\n", "encodeMute showOsd=false");
            t.Check(BleProtocol::encodeMute(true) == "MUTE 1\n", "encodeMute showOsd=true");
            t.Check(BleProtocol::Command::Ping().Encode() == "PING\n", "Encode PING");

            // 最大 113 字节 Token（"令" 3 字节 + 110 个 'x' = 113 字节，整帧 119 字节 < 120）
            std::string maxToken = std::string("令") + std::string(110, 'x');
            auto maxEncoded = BleProtocol::Command::Auth(maxToken).Encode();
            t.Check(maxEncoded.has_value() && maxEncoded->size() == 119, "113-byte token produces 119-byte frame");

            t.Check(!BleProtocol::Command::Auth(maxToken + "x").Encode().has_value(), "Reject 114-byte token");
            t.Check(!BleProtocol::Command::Auth("").Encode().has_value(), "Reject empty token");
            t.Check(!BleProtocol::Command::Auth("bad\nSTATE").Encode().has_value(), "Reject newline in token");
            t.Check(!BleProtocol::Command::Auth("bad\r").Encode().has_value(), "Reject CR in token");
            t.Check(!BleProtocol::Command::Auth(std::string("bad\0tok", 7)).Encode().has_value(), "Reject NUL in token");
            t.Check(!BleProtocol::Command::Auth("bad\x7F").Encode().has_value(), "Reject DEL (127) in token");

            t.Check(!BleProtocol::Command::Source(25).Encode().has_value(), "Reject unknown source ID");
            t.Check(BleProtocol::Command::Backlight(0).Encode() == "BACKLIGHT 0\n", "Encode BACKLIGHT 0 soft screen-off");
            t.Check(!BleProtocol::Command::Backlight(-1).Encode().has_value(), "Reject backlight -1");
            t.Check(!BleProtocol::Command::Backlight(101).Encode().has_value(), "Reject backlight 101");
            t.Check(!BleProtocol::Command::Volume(-1).Encode().has_value(), "Reject volume -1");
            t.Check(!BleProtocol::Command::Volume(-1, true).Encode().has_value(), "Reject volume -1 with showOsd=true");
            t.Check(!BleProtocol::Command::Volume(101).Encode().has_value(), "Reject volume 101");
            t.Check(!BleProtocol::Command::Volume(101, true).Encode().has_value(), "Reject volume 101 with showOsd=true");
            t.Check(!BleProtocol::encodeVolume(-1, true).has_value(), "encodeVolume reject -1");
            t.Check(!BleProtocol::encodeVolume(101, true).has_value(), "encodeVolume reject 101");
        });

        t.Case("LineBuffer 支持跨包 UTF-8 切分、多行粘包与超长行恢复", [&] {
            BleProtocol::LineBuffer buffer;
            std::string first = R"({"ok":false,"cmd":"AUTH","err":"令牌"})";
            std::string second = R"({"ok":true,"cmd":"PING"})";

            // 在多字节 UTF-8 字符中间切开
            size_t utf8Pos = 0;
            while (utf8Pos < first.size() && static_cast<unsigned char>(first[utf8Pos]) < 0x80) ++utf8Pos;
            size_t splitAt = utf8Pos + 1;

            auto r1 = buffer.Append(std::string_view(first).substr(0, splitAt));
            t.Check(r1.ok && r1.lines.empty(), "Hold incomplete first fragment");

            std::string mergedChunk = first.substr(splitAt) + "\n" + second + "\n{";
            auto r2 = buffer.Append(mergedChunk);
            t.Check(r2.ok && r2.lines.size() == 2 && r2.lines[0] == first && r2.lines[1] == second,
                "Emit two coalesced lines while retaining trailing '{'");

            auto r3 = buffer.Append("}\n");
            t.Check(r3.ok && r3.lines.size() == 1 && r3.lines[0] == "{}", "Emit completed trailing line");

            // > 512 字节超长行应报错并清空缓冲，后续合法行正常恢复
            std::string oversized(513, 'A');
            auto r4 = buffer.Append(oversized);
            t.Check(!r4.ok && buffer.PendingSize() == 0, "Reject >512-byte line and reset buffer");

            auto r5 = buffer.Append(second + "\n");
            t.Check(r5.ok && r5.lines.size() == 1 && r5.lines[0] == second, "Recover cleanly after oversized line");
        });
    }

    void TestResponseDecodeAndBackoff(TestRunner& t)
    {
        t.Case("解析 AUTH / STATE / PING / 错误应答，忽略未知扩展字段并拒绝非法报文", [&] {
            auto authOk = BleProtocol::Response::Decode(R"({"ok":true,"cmd":"AUTH","deviceId":"a3f91c02"})");
            t.Check(authOk.has_value() && authOk->ok && authOk->cmd == BleProtocol::CommandName::Auth &&
                    authOk->deviceId == "A3F91C02",
                "Decode AUTH success with normalized deviceId");

            auto state = BleProtocol::Response::Decode(
                R"({"ok":true,"cmd":"STATE","source":29,"volume":24,"volumeMax":100,"muted":false,"backlight":65,"fwVer":"2.1.0","extra":{"hdr":true,"gain":1.5},"tags":[1,2,3]})");
            t.Check(state.has_value(), "Decode STATE ignoring unknown future extension fields");
            t.Check(state->source == 29 && state->volume == 24 && state->volumeMax == 100 &&
                    state->muted == false && state->backlight == 65,
                "Verify all STATE fields");

            auto ping = BleProtocol::Response::Decode(R"({"ok":true,"cmd":"PING"})");
            t.Check(ping.has_value() && ping->ok && ping->cmd == BleProtocol::CommandName::Ping, "Decode PING");

            auto denied = BleProtocol::Response::Decode(R"({"ok":false,"cmd":"AUTH","err":"unauthorized"})");
            t.Check(denied.has_value() && !denied->ok && denied->err == "unauthorized", "Decode unauthorized");

            auto limited = BleProtocol::Response::Decode(R"({"ok":false,"cmd":"AUTH","err":"rate_limited"})");
            t.Check(limited.has_value() && !limited->ok && limited->err == BleProtocol::kRateLimitedError,
                "Decode rate_limited");

            // Unicode \uXXXX 转义解析
            auto unicodeErr = BleProtocol::Response::Decode(R"({"ok":false,"cmd":"SOURCE","err":"\u672a\u5c31\u7eea"})");
            t.Check(unicodeErr.has_value() && unicodeErr->err == "未就绪", "Decode JSON \\uXXXX escapes");

            // 非法报文必须拒绝
            for (std::string_view bad : {
                std::string_view(R"({"ok":true,"cmd":"SHELL"})"),
                std::string_view(R"({"ok":false,"cmd":"AUTH"})"),
                std::string_view(R"({"ok":false,"cmd":"AUTH","err":""})"),
                std::string_view(R"({"ok":true,"cmd":"AUTH","err":"unexpected"})"),
                std::string_view(R"({"ok":true,"cmd":"AUTH","deviceId":"not-hex"})"),
                std::string_view(R"({"ok":true,"cmd":"STATE","volume":101})"),
                std::string_view(R"({"ok":true,"cmd":"STATE","backlight":-1})"),
                std::string_view(R"({"ok":true,"cmd":"STATE","backlight":101})"),
                std::string_view(R"({"ok":true,"cmd":"STATE","pictureMode":1000})"),
                std::string_view(R"({"ok":true,"cmd":"STATE","localDimming":4})"),
                std::string_view(R"({"ok":true,"cmd":"STATE","localDimming":-1})"),
                std::string_view(R"({"ok":true,"cmd":"STATE","source":99})"),
                std::string_view(R"({"ok":true,"cmd":"STATE","volumeMax":50})"),
                std::string_view(R"([1,2,3])"),
                std::string_view(R"({"ok":true,"cmd":"PING"} trailing)")
            })
            {
                t.Check(!BleProtocol::Response::Decode(bad).has_value(), "Reject malformed response");
            }
        });

        t.Case("指数重连退避与 rate_limited 30s 防爆破锁定退避计算", [&] {
            int cur = BleProtocol::kInitialRetryBackoffMs;
            std::vector<int> waits;
            for (int i = 0; i < 6; ++i)
            {
                auto step = BleProtocol::ComputeRetryBackoffMs(cur);
                waits.push_back(step.waitMs);
                cur = step.nextBackoffMs;
            }
            t.Check(waits == std::vector<int>({ 1000, 2000, 4000, 8000, 15000, 15000 }),
                "Exponential backoff caps at 15000ms");

            auto locked = BleProtocol::ComputeRetryBackoffMs(1000, BleProtocol::kRateLimitedError);
            t.Check(locked.waitMs == 30000 && locked.nextBackoffMs == 2000,
                "rate_limited enforces 30000ms lockout wait");
        });
    }

    void TestPictureAndDimming(TestRunner& t)
    {
        using namespace BleProtocol;

        t.Case("PictureMode 分类、HDR 集合与 SDR/HDR 目标值全映射（与 macOS 逐数一致）", [&] {
            for (int raw : { 14, 69, 70, 71, 72, 73, 18, 30, 31, 32, 33, 34 })
                t.Check(PictureModeFromRaw(raw) == PictureMode::Standard, "Standard raw " + std::to_string(raw));
            for (int raw : { 10, 64, 65, 66, 67, 68, 16, 25, 26, 27, 28, 29, 13 })
                t.Check(PictureModeFromRaw(raw) == PictureMode::Game, "Game raw " + std::to_string(raw));
            for (int raw : { 9, 17 })
                t.Check(PictureModeFromRaw(raw) == PictureMode::Movie, "Movie raw " + std::to_string(raw));
            t.Check(PictureModeFromRaw(0) == PictureMode::Unknown && PictureModeFromRaw(999) == PictureMode::Unknown,
                "Unknown raw");

            std::vector<int> hdr = { 4, 5, 6, 13, 15, 16, 17, 18, 19, 22, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35,
                                     55, 59, 61, 76 };
            t.Check(hdr.size() == 25 && kHdrPictureRawValues.size() == 25, "HDR raw count matches macOS (25 entries)");
            for (int raw = 0; raw <= 999; ++raw)
            {
                bool expected = std::find(hdr.begin(), hdr.end(), raw) != hdr.end();
                t.Check(IsHdrPictureModeRaw(raw) == expected, "HDR membership raw " + std::to_string(raw));
            }
            t.Check(!IsHdrPictureModeRaw(14) && !IsHdrPictureModeRaw(10) && !IsHdrPictureModeRaw(9), "SDR targets not HDR");
            t.Check(IsHdrPictureModeRaw(18) && IsHdrPictureModeRaw(16) && IsHdrPictureModeRaw(17), "HDR targets are HDR");

            t.Check(TargetPictureModeRaw(PictureMode::Standard, false) == 14, "Standard SDR");
            t.Check(TargetPictureModeRaw(PictureMode::Standard, true) == 18, "Standard HDR");
            t.Check(TargetPictureModeRaw(PictureMode::Game, false) == 10, "Game SDR");
            t.Check(TargetPictureModeRaw(PictureMode::Game, true) == 16, "Game HDR");
            t.Check(TargetPictureModeRaw(PictureMode::Movie, false) == 9, "Movie SDR");
            t.Check(TargetPictureModeRaw(PictureMode::Movie, true) == 17, "Movie HDR");
            t.Check(TargetPictureModeRaw(PictureMode::Unknown, false) == -1, "Unknown has no target");

            for (int raw = -2; raw <= 1000; ++raw)
            {
                bool expected = raw == 14 || raw == 18 || raw == 10 || raw == 16 || raw == 9 || raw == 17;
                t.Check(IsValidTargetPictureModeRaw(raw) == expected, "Valid target raw " + std::to_string(raw));
            }
            t.Check(ParsePictureModeRawText(" 14\n") == 14 && !ParsePictureModeRawText("1000").has_value() &&
                    !ParsePictureModeRawText("null").has_value() && !ParsePictureModeRawText("").has_value(),
                "Parse picture_mode text");
        });

        t.Case("LocalDimming 四档解析与摘要文案", [&] {
            t.Check(ParseLocalDimming(0) == LocalDimmingLevel::Off && ParseLocalDimming(3) == LocalDimmingLevel::High,
                "Parse 0 and 3");
            t.Check(!ParseLocalDimming(4).has_value() && !ParseLocalDimming(-1).has_value(), "Reject out of range");
            t.Check(ParseLocalDimmingText(" 2\n") == LocalDimmingLevel::Medium, "Parse text with whitespace");
            t.Check(!ParseLocalDimmingText("null").has_value() && !ParseLocalDimmingText("").has_value() &&
                    !ParseLocalDimmingText("9").has_value(), "Reject invalid text");

            t.Check(PictureSummary(PictureMode::Standard, false, LocalDimmingLevel::Medium) == "标准 · 控光中", "SDR summary");
            t.Check(PictureSummary(PictureMode::Game, true, LocalDimmingLevel::High) == "HDR 游戏 · 控光高", "HDR summary");
            t.Check(PictureSummary(PictureMode::Unknown, true, std::nullopt) == "HDR", "HDR only summary");
            t.Check(PictureSummary(PictureMode::Unknown, false, std::nullopt).empty(), "Empty summary");
            t.Check(PictureSummary(PictureMode::Movie, false, std::nullopt) == "电影", "Mode only summary");
        });

        t.Case("PICMODE / DIMMING / BACKLIGHT 0 编码与 STATE JSON 解析", [&] {
            t.Check(Command::PicMode(14).Encode() == "PICMODE 14\n", "Encode PICMODE 14");
            t.Check(Command::PicMode(17).Encode() == "PICMODE 17\n", "Encode PICMODE 17");
            t.Check(!Command::PicMode(69).Encode().has_value() && !Command::PicMode(0).Encode().has_value(),
                "Reject non-target PICMODE");
            t.Check(Command::Dimming(0).Encode() == "DIMMING 0\n" && Command::Dimming(3).Encode() == "DIMMING 3\n",
                "Encode DIMMING 0..3");
            t.Check(!Command::Dimming(4).Encode().has_value() && !Command::Dimming(-1).Encode().has_value(),
                "Reject DIMMING out of range");
            t.Check(Command::Backlight(0).Encode() == "BACKLIGHT 0\n", "Encode BACKLIGHT 0");
            t.Check(ParseCommandName("PICMODE") == CommandName::PicMode && ParseCommandName("DIMMING") == CommandName::Dimming,
                "Parse new command names");

            auto state = Response::Decode(
                R"({"ok":true,"cmd":"STATE","source":29,"volume":24,"volumeMax":100,"muted":false,"backlight":0,"pictureMode":18,"localDimming":3})");
            t.Check(state && state->backlight == 0 && state->pictureMode == 18 && state->localDimming == 3,
                "Decode STATE with pictureMode / localDimming / backlight 0");
            auto alias = Response::Decode(R"({"ok":true,"cmd":"PICMODE","pic":10,"ld":1})");
            t.Check(alias && alias->cmd == CommandName::PicMode && alias->pictureMode == 10 && alias->localDimming == 1,
                "Decode pic / ld aliases");
            auto legacy = Response::Decode(R"({"ok":true,"cmd":"STATE","backlight":65})");
            t.Check(legacy && !legacy->pictureMode && !legacy->localDimming, "Legacy STATE lacks new fields");
        });

        t.Case("DecideBleFallback：断连走 ADB、旧 APK 保留 BLE 并单次回退 ADB", [&] {
            TransportHealth adbOk{ true, true, 30, {} };
            TransportHealth adbOff{ true, false, std::nullopt, {} };
            TransportHealth adbUnconfigured{ false, false, std::nullopt, {} };

            t.Check(DecideBleFallback(std::nullopt, adbOk) == BleFallbackAction::FailoverToAdb, "Timeout -> failover");
            t.Check(DecideBleFallback(std::nullopt, adbOff) == BleFallbackAction::None, "Timeout without ADB -> none");
            t.Check(DecideBleFallback(std::nullopt, adbUnconfigured) == BleFallbackAction::None, "Timeout unconfigured");

            auto unknown = Response::Decode(R"({"ok":false,"cmd":"PICMODE","err":"unknown_command"})");
            auto unknownCmd = Response::Decode(R"({"ok":false,"cmd":"DIMMING","err":"unknown_cmd"})");
            t.Check(unknown && unknownCmd, "Decode unknown_command responses");
            t.Check(DecideBleFallback(unknown, adbOk) == BleFallbackAction::FallbackViaAdbKeepingBle, "unknown_command");
            t.Check(DecideBleFallback(unknownCmd, adbOk) == BleFallbackAction::FallbackViaAdbKeepingBle, "unknown_cmd");
            t.Check(DecideBleFallback(unknown, adbOff) == BleFallbackAction::None, "unknown_command without ADB");

            auto invalidZero = Response::Decode(R"({"ok":false,"cmd":"BACKLIGHT","err":"invalid_argument"})");
            t.Check(DecideBleFallback(invalidZero, adbOk, true) == BleFallbackAction::FallbackViaAdbKeepingBle,
                "BACKLIGHT 0 invalid_argument -> ADB, BLE kept");
            t.Check(DecideBleFallback(invalidZero, adbOk, false) == BleFallbackAction::None,
                "Genuine invalid_argument does not fall back");
            auto invalidPic = Response::Decode(R"({"ok":false,"cmd":"PICMODE","err":"invalid_argument"})");
            t.Check(DecideBleFallback(invalidPic, adbOk) == BleFallbackAction::FallbackViaAdbKeepingBle,
                "PICMODE invalid_argument -> ADB");

            auto okResp = Response::Decode(R"({"ok":true,"cmd":"PICMODE","pictureMode":14})");
            t.Check(DecideBleFallback(okResp, adbOk) == BleFallbackAction::None, "ok -> none");
            auto unauth = Response::Decode(R"({"ok":false,"cmd":"STATE","err":"unauthorized"})");
            t.Check(DecideBleFallback(unauth, adbOk) == BleFallbackAction::None, "unauthorized -> none");
            t.Check(TransportRouter::DecideBleFallback(unknown, adbOk) == BleFallbackAction::FallbackViaAdbKeepingBle,
                "Reachable via TransportRouter namespace");
        });
    }

    void TestTransportRouterAndConfig(TestRunner& t)
    {
        t.Case("双通道路由：按实测延迟择优、平局/首轮优先蓝牙与主通道即时故障转移", [&] {
            using BleProtocol::TransportHealth;
            using BleProtocol::TransportKind;
            using namespace BleProtocol::TransportRouter;

            TransportHealth fastBle{ true, true, 22, {} };
            TransportHealth slowAdb{ true, true, 145, {} };
            auto sel1 = Select(fastBle, slowAdb);
            t.Check(sel1.primary == TransportKind::Bluetooth &&
                    sel1.standbyOnline == TransportKind::Adb &&
                    sel1.configuredBackup == TransportKind::Adb,
                "Prefer lower-latency BLE with ADB hot standby");

            TransportHealth slowBle{ true, true, 95, {} };
            TransportHealth fastAdb{ true, true, 30, {} };
            auto sel2 = Select(slowBle, fastAdb);
            t.Check(sel2.primary == TransportKind::Adb &&
                    sel2.standbyOnline == TransportKind::Bluetooth,
                "Prefer ADB when measured RTT is strictly lower than BLE");

            TransportHealth tiedBle{ true, true, 40, {} };
            TransportHealth tiedAdb{ true, true, 40, {} };
            t.Check(Select(tiedBle, tiedAdb).primary == TransportKind::Bluetooth,
                "Tie-breaker prefers Bluetooth");

            TransportHealth unmeasuredBle{ true, true, std::nullopt, {} };
            t.Check(Select(unmeasuredBle, slowAdb).primary == TransportKind::Bluetooth,
                "Initial unmeasured BLE still preferred over ADB");

            auto failover = Select(fastBle, slowAdb, TransportKind::Bluetooth);
            t.Check(failover.primary == TransportKind::Adb &&
                    !failover.standbyOnline.has_value() &&
                    failover.configuredBackup == TransportKind::Bluetooth,
                "Immediate failover to ADB when primary BLE fails");

            TransportHealth offlineBle{ true, false, std::nullopt, {} };
            TransportHealth offlineAdb{ true, false, std::nullopt, {} };
            auto bothOffline = Select(offlineBle, offlineAdb);
            t.Check(!bothOffline.IsOnline() && !bothOffline.primary.has_value(),
                "Both offline yields no primary transport");
        });

        t.Case("多显示器 JSON 编解码往返与旧版单一 DeviceAddress / AdbAddress 无损迁移", [&] {
            t.Check(BleProtocol::NormalizeAdbAddress(" 192.168.3.160 \n") == "192.168.3.160:5555",
                "Append default :5555 port");
            t.Check(BleProtocol::NormalizeAdbAddress("10.0.0.8:5556") == "10.0.0.8:5556",
                "Keep explicit port");
            t.Check(!BleProtocol::NormalizeAdbAddress("999.1.1.1").has_value(), "Reject invalid octet");
            t.Check(!BleProtocol::NormalizeAdbAddress("1.2.3.4:70000").has_value(), "Reject invalid port");
            t.Check(!BleProtocol::NormalizeAdbAddress("localhost").has_value(), "Reject non-IPv4");

            // 全新安装无旧键值 -> 空列表
            t.Check(BleProtocol::MigrateLegacySingleMonitor(std::nullopt, std::nullopt, "id-0").empty(),
                "Fresh install has no migrated profiles");

            // 旧版 DeviceAddress 自动迁移
            auto fromDeviceAddr = BleProtocol::MigrateLegacySingleMonitor("192.168.1.88", std::nullopt, "uuid-1");
            t.Check(fromDeviceAddr.size() == 1 &&
                    fromDeviceAddr[0].id == "uuid-1" &&
                    fromDeviceAddr[0].adbEnabled &&
                    !fromDeviceAddr[0].bleEnabled &&
                    fromDeviceAddr[0].adbAddress == "192.168.1.88:5555" &&
                    fromDeviceAddr[0].HasValidAdb(),
                "Migrate legacy DeviceAddress seamlessly");

            // 旧版 AdbAddress 自动迁移
            auto fromAdbAddr = BleProtocol::MigrateLegacySingleMonitor(std::nullopt, "10.0.0.15:5555", "uuid-2");
            t.Check(fromAdbAddr.size() == 1 &&
                    fromAdbAddr[0].id == "uuid-2" &&
                    fromAdbAddr[0].adbAddress == "10.0.0.15:5555",
                "Migrate legacy AdbAddress seamlessly");

            // 多显示器 JSON 序列化与反序列化往返（含中文名、引号转义与向后兼容扩展键）
            BleProtocol::MonitorProfileData left;
            left.id = "mon-left";
            left.name = "左屏 \"主工作区\"";
            left.bleEnabled = true;
            left.bleDeviceId = "a3f9-1c02";
            left.bleToken = "Tok\\Left\"88";
            left.bleAddress = "aa:bb:cc:dd:ee:01";
            left.adbEnabled = true;
            left.adbAddress = "192.168.3.160:5555";

            BleProtocol::MonitorProfileData right;
            right.id = "mon-right";
            right.name = "右屏";
            right.bleEnabled = true;
            right.bleToken = "81927364";
            right.adbEnabled = false;

            std::string json = BleProtocol::SerializeMonitorProfilesJson({ left, right });
            auto decoded = BleProtocol::DeserializeMonitorProfilesJson(json);
            t.Check(decoded.has_value() && decoded->size() == 2, "Round-trip 2 monitor profiles");
            t.Check((*decoded)[0].id == "mon-left" &&
                    (*decoded)[0].name == "左屏 \"主工作区\"" &&
                    (*decoded)[0].bleDeviceId == "A3F91C02" &&
                    (*decoded)[0].bleToken == "Tok\\Left\"88" &&
                    (*decoded)[0].bleAddress == "AA:BB:CC:DD:EE:01" &&
                    (*decoded)[0].HasDualTransport(),
                "Left dual-transport profile intact");
            t.Check((*decoded)[1].id == "mon-right" &&
                    (*decoded)[1].HasValidBle() &&
                    !(*decoded)[1].HasValidAdb() &&
                    !(*decoded)[1].HasDualTransport(),
                "Right BLE-only profile intact");
        });

        t.Case("linkedDisplayKey JSON 往返、UTF-8 保真与旧版 JSON 向后兼容", [&] {
            BleProtocol::MonitorProfileData bound;
            bound.id = "mon-bound";
            bound.name = "Redmi G Pro 27U";
            bound.adbEnabled = true;
            bound.adbAddress = "192.168.3.160:5555";
            bound.linkedDisplayKey = "\\\\?\\DISPLAY#MIA0A01#5&abc&0&UID4352#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}";

            BleProtocol::MonitorProfileData unbound;
            unbound.id = "mon-unbound";
            unbound.bleEnabled = true;
            unbound.bleToken = "81927364";

            BleProtocol::MonitorProfileData utf8Key;
            utf8Key.id = "mon-utf8";
            utf8Key.adbEnabled = true;
            utf8Key.adbAddress = "192.168.3.161:5555";
            utf8Key.linkedDisplayKey = "\\\\.\\DISPLAY2 \"主屏\"";

            std::string json = BleProtocol::SerializeMonitorProfilesJson({ bound, unbound, utf8Key });
            auto decoded = BleProtocol::DeserializeMonitorProfilesJson(json);
            t.Check(decoded.has_value() && decoded->size() == 3, "Round-trip 3 profiles with linkedDisplayKey");
            t.Check((*decoded)[0].linkedDisplayKey == bound.linkedDisplayKey, "Bound linkedDisplayKey intact (backslashes)");
            t.Check((*decoded)[1].linkedDisplayKey.empty(), "Unbound profile keeps empty linkedDisplayKey");
            t.Check((*decoded)[2].linkedDisplayKey == utf8Key.linkedDisplayKey, "UTF-8 / quote linkedDisplayKey intact");

            // 旧版注册表 JSON 不含 linkedDisplayKey 字段：缺省为空串，其余字段无损
            std::string legacy =
                "[{\"id\":\"old-1\",\"name\":\"Redmi G Pro 27U\",\"bleEnabled\":false,\"bleDeviceId\":\"\","
                "\"bleToken\":\"81927364\",\"bleAddress\":\"\",\"adbEnabled\":true,\"adbAddress\":\"192.168.3.160:5555\"}]";
            auto legacyDecoded = BleProtocol::DeserializeMonitorProfilesJson(legacy);
            t.Check(legacyDecoded.has_value() && legacyDecoded->size() == 1, "Decode legacy JSON without linkedDisplayKey");
            t.Check((*legacyDecoded)[0].linkedDisplayKey.empty() && (*legacyDecoded)[0].HasValidAdb(),
                "Legacy profile defaults linkedDisplayKey to empty and keeps ADB");
        });

        t.Case("manualDisplayOverride JSON 往返与旧版 JSON 缺省为 false", [&] {
            BleProtocol::MonitorProfileData manual;
            manual.id = "mon-manual";
            manual.adbEnabled = true;
            manual.adbAddress = "192.168.3.160:5555";
            manual.linkedDisplayKey = "\\\\.\\DISPLAY2";
            manual.manualDisplayOverride = true;

            BleProtocol::MonitorProfileData automatic;
            automatic.id = "mon-auto";
            automatic.adbEnabled = true;
            automatic.adbAddress = "192.168.3.161:5555";

            auto decoded = BleProtocol::DeserializeMonitorProfilesJson(
                BleProtocol::SerializeMonitorProfilesJson({ manual, automatic }));
            t.Check(decoded.has_value() && decoded->size() == 2, "Round-trip 2 profiles with manualDisplayOverride");
            t.Check((*decoded)[0].manualDisplayOverride, "manualDisplayOverride=true survives round-trip");
            t.Check(!(*decoded)[1].manualDisplayOverride, "manualDisplayOverride=false survives round-trip");

            std::string legacy =
                "[{\"id\":\"old-1\",\"name\":\"Redmi G Pro 27U\",\"bleEnabled\":false,\"bleDeviceId\":\"\","
                "\"bleToken\":\"81927364\",\"bleAddress\":\"\",\"adbEnabled\":true,\"adbAddress\":\"192.168.3.160:5555\","
                "\"linkedDisplayKey\":\"\\\\\\\\.\\\\DISPLAY1\"}]";
            auto legacyDecoded = BleProtocol::DeserializeMonitorProfilesJson(legacy);
            t.Check(legacyDecoded.has_value() && legacyDecoded->size() == 1, "Decode legacy JSON without manualDisplayOverride");
            t.Check(!(*legacyDecoded)[0].manualDisplayOverride && !(*legacyDecoded)[0].linkedDisplayKey.empty(),
                "Legacy profile defaults manualDisplayOverride to false and keeps linkedDisplayKey");
        });

        t.Case("lastKnownLocalPort JSON 往返、非法值过滤与旧版 JSON 向后兼容", [&] {
            BleProtocol::MonitorProfileData withDp;
            withDp.id = "mon-dp";
            withDp.adbEnabled = true;
            withDp.adbAddress = "192.168.3.160:5555";
            withDp.lastKnownLocalPort = 29;

            BleProtocol::MonitorProfileData withHdmi;
            withHdmi.id = "mon-hdmi";
            withHdmi.adbEnabled = true;
            withHdmi.adbAddress = "192.168.3.161:5555";
            withHdmi.lastKnownLocalPort = 23;

            BleProtocol::MonitorProfileData withoutPort;
            withoutPort.id = "mon-none";
            withoutPort.adbEnabled = true;
            withoutPort.adbAddress = "192.168.3.162:5555";

            BleProtocol::MonitorProfileData withInvalid;
            withInvalid.id = "mon-invalid";
            withInvalid.adbEnabled = true;
            withInvalid.adbAddress = "192.168.3.163:5555";
            withInvalid.lastKnownLocalPort = 99;

            auto encoded = BleProtocol::SerializeMonitorProfilesJson({ withDp, withHdmi, withoutPort, withInvalid });
            t.Check(encoded.find("\"lastKnownLocalPort\":29") != std::string::npos, "Valid port 29 serialized");
            t.Check(encoded.find("\"lastKnownLocalPort\":23") != std::string::npos, "Valid port 23 serialized");
            t.Check(encoded.find("\"lastKnownLocalPort\":99") == std::string::npos, "Invalid port 99 omitted from JSON");

            auto decoded = BleProtocol::DeserializeMonitorProfilesJson(encoded);
            t.Check(decoded.has_value() && decoded->size() == 4, "Round-trip 4 profiles with lastKnownLocalPort");
            t.Check((*decoded)[0].lastKnownLocalPort == std::optional<int>(29), "Port 29 survives round-trip");
            t.Check((*decoded)[1].lastKnownLocalPort == std::optional<int>(23), "Port 23 survives round-trip");
            t.Check(!(*decoded)[2].lastKnownLocalPort.has_value(), "Missing port stays nullopt");
            t.Check(!(*decoded)[3].lastKnownLocalPort.has_value(), "Invalid port omitted and decodes as nullopt");

            // 全部合法源 23/24/29/30 往返 + 非法值/旧 JSON 缺字段兼容
            std::string mixed =
                "[{\"id\":\"p-24\",\"adbEnabled\":true,\"adbAddress\":\"192.168.3.10:5555\",\"lastKnownLocalPort\":24},"
                "{\"id\":\"p-30\",\"adbEnabled\":true,\"adbAddress\":\"192.168.3.11:5555\",\"lastKnownLocalPort\":30},"
                "{\"id\":\"p-bad\",\"adbEnabled\":true,\"adbAddress\":\"192.168.3.12:5555\",\"lastKnownLocalPort\":77},"
                "{\"id\":\"p-str\",\"adbEnabled\":true,\"adbAddress\":\"192.168.3.13:5555\",\"lastKnownLocalPort\":\"29\"},"
                "{\"id\":\"p-legacy\",\"adbEnabled\":true,\"adbAddress\":\"192.168.3.14:5555\"}]";
            auto mixedDecoded = BleProtocol::DeserializeMonitorProfilesJson(mixed);
            t.Check(mixedDecoded.has_value() && mixedDecoded->size() == 5, "Decode mixed valid/invalid/legacy lastKnownLocalPort");
            t.Check((*mixedDecoded)[0].lastKnownLocalPort == std::optional<int>(24), "Port 24 decoded");
            t.Check((*mixedDecoded)[1].lastKnownLocalPort == std::optional<int>(30), "Port 30 decoded");
            t.Check(!(*mixedDecoded)[2].lastKnownLocalPort.has_value(), "Invalid int port 77 rejected to nullopt");
            t.Check(!(*mixedDecoded)[3].lastKnownLocalPort.has_value(), "Wrong type string port rejected to nullopt");
            t.Check(!(*mixedDecoded)[4].lastKnownLocalPort.has_value(), "Legacy JSON without lastKnownLocalPort defaults to nullopt");
        });

        t.Case("ADB 一键配对蓝牙辅助纯函数（Token 沿用、Hex 编码、广播解析与无障碍防注入合并）", [&] {
            using namespace BleProtocol::Provisioner;
            t.Check(TokenToProvision("71833459", "00000000") == "71833459", "Keep existing custom token");
            t.Check(TokenToProvision(BleProtocol::kDefaultBleToken, "12345678") == "12345678",
                "Replace legacy default token with random token");
            t.Check(TokenToProvision("bad\ntok", "87654321") == "87654321",
                "Replace invalid token containing control chars");
            t.Check(HexEncode("59035748") == "3539303335373438", "Hex encode token");

            auto b1 = ParseBroadcastOutput("Broadcasting: Intent {}\nBroadcast completed: result=-1, data=\"CB4E64FF\"");
            t.Check(b1.accepted && b1.deviceId == "CB4E64FF", "Parse accepted broadcast with deviceId");
            auto b2 = ParseBroadcastOutput("Broadcast completed: result=0");
            t.Check(!b2.accepted && !b2.deviceId.has_value() && !b2.effectiveToken.has_value(), "Detect rejected broadcast");
            t.Check(!b1.effectiveToken.has_value(), "Legacy data=\"<deviceId>\" has no effectiveToken");

            // 双机（Mac + Windows）复用显示器已有 Token：新版 data="<deviceId>:<effectiveToken>"
            auto b3 = ParseBroadcastOutput("Broadcast completed: result=-1, data=\"cb4e-64ff:59035748\"");
            t.Check(b3.accepted && b3.deviceId == "CB4E64FF" && b3.effectiveToken == "59035748",
                "Parse deviceId:effectiveToken and keep existing token");
            auto b4 = ParseBroadcastOutput("Broadcast completed: result=-1, data=\"CB4E64FF:Tok:with:colons\"");
            t.Check(b4.deviceId == "CB4E64FF" && b4.effectiveToken == "Tok:with:colons",
                "Split only at first colon");
            auto b5 = ParseBroadcastOutput("Broadcast completed: result=-1, data=\"CB4E64FF:\"");
            t.Check(b5.accepted && b5.deviceId == "CB4E64FF" && !b5.effectiveToken.has_value(),
                "Empty token after colon is ignored");
            auto b6 = ParseBroadcastOutput("Broadcast completed: result=-1, data=\"zzzz:59035748\"");
            t.Check(!b6.deviceId.has_value() && b6.effectiveToken == "59035748", "Invalid id does not drop token");

            t.Check(MergedAccessibilityServices("null") == kAccessibilityService, "Enable accessibility from null");
            t.Check(MergedAccessibilityServices("a.b/.C") == std::string("a.b/.C:") + std::string(kAccessibilityService),
                "Append accessibility service");
            t.Check(!MergedAccessibilityServices(std::string("a.b/.C:") + std::string(kAccessibilityService)).has_value(),
                "Do not duplicate already enabled service");
            t.Check(!MergedAccessibilityServices("a.b/.C'; reboot").has_value(),
                "Reject suspicious shell characters");

            t.Check(ClassifyInstallFailure("Failure [INSTALL_FAILED_UPDATE_INCOMPATIBLE: signatures do not match]")
                .signatureMismatch, "Detect APK signature mismatch");
        });
    }

    void TestPortHostProtocolAndAttribution(TestRunner& t)
    {
        using namespace BleProtocol;
        using namespace PortHostSync;
        using SystemDisplay::DisplayTransportFamily;

        t.Case("PORT_HOST 指令编解码、JSON ports/plugged 解析与旧 APK 回退", [&] {
            t.Check(ParseCommandName("PORT_HOST") == CommandName::PortHost, "Parse PORT_HOST command name");
            t.Check(CommandNameToString(CommandName::PortHost) == "PORT_HOST", "Stringify PORT_HOST");

            t.Check(Command::PortHostClaim(29, "win", "A1B2C3D4").Encode() == "PORT_HOST 29 win A1B2C3D4\n",
                "Encode PORT_HOST claim win on DP");
            t.Check(Command::PortHostClaim(29, "win", "a1b2c3d4").Encode() == "PORT_HOST 29 win A1B2C3D4\n",
                "Encode PORT_HOST claim uppercases hostId");
            t.Check(Command::PortHostClaim(30, "mac", "DEADBEEF").Encode() == "PORT_HOST 30 mac DEADBEEF\n",
                "Encode PORT_HOST claim mac on USB-C");
            t.Check(Command::PortHostClaim(23, "win", "ab-1").Encode() == "PORT_HOST 23 win AB-1\n",
                "Accept 4-char hostId boundary with hyphen and uppercase");
            t.Check(Command::PortHostClaim(24, "mac", "a1b2_c3d4-e5f600").Encode() == "PORT_HOST 24 mac A1B2_C3D4-E5F600\n",
                "Accept 16-char hostId boundary with underscore/hyphen and uppercase");
            t.Check(Command::PortHostClear(0, "a1b2c3d4").Encode() == "PORT_HOST 0 clear A1B2C3D4\n",
                "Encode PORT_HOST clear all uppercases hostId");
            t.Check(Command::PortHostClear(23, "A1B2C3D4").Encode() == "PORT_HOST 23 clear A1B2C3D4\n",
                "Encode PORT_HOST clear specific port");

            // 非法参数拒绝（含 4..16 位 hostId 长度边界，严格对齐 Android PortHostRegistry）
            t.Check(!Command::PortHostClaim(0, "win", "A1B2C3D4").Encode().has_value(), "Reject source 0 for claim");
            t.Check(!Command::PortHostClaim(99, "win", "A1B2C3D4").Encode().has_value(), "Reject invalid source");
            t.Check(!Command::PortHostClaim(29, "linux", "A1B2C3D4").Encode().has_value(), "Reject unsupported OS");
            t.Check(!Command::PortHostClaim(29, "win", "").Encode().has_value(), "Reject empty hostId");
            t.Check(!Command::PortHostClaim(29, "win", "ABC").Encode().has_value(), "Reject <4-char hostId");
            t.Check(!Command::PortHostClaim(29, "win", "0123456789ABCDEF0").Encode().has_value(), "Reject >16-char hostId");
            t.Check(!Command::PortHostClaim(29, "win", "bad id").Encode().has_value(), "Reject spaces in hostId");
            t.Check(!Command::PortHostClear(0, "A1B").Encode().has_value(), "Reject <4-char hostId in clear");
            t.Check(!Command::PortHostClear(99, "A1B2C3D4").Encode().has_value(), "Reject invalid clear source");

            // STATE / PORT_HOST JSON 解析 ports & plugged
            auto stateWithPorts = Response::Decode(
                R"({"ok":true,"cmd":"STATE","source":29,"ports":{"29":"win","30":"mac"},"plugged":[23,29]})");
            t.Check(stateWithPorts.has_value() && stateWithPorts->portHosts.has_value() && stateWithPorts->pluggedPorts.has_value(),
                "Decode STATE with ports and plugged");
            t.Check(stateWithPorts->portHosts->at(29) == ConnectedHostOS::Win &&
                    stateWithPorts->portHosts->at(30) == ConnectedHostOS::Mac &&
                    stateWithPorts->pluggedPorts->size() == 2 &&
                    (*stateWithPorts->pluggedPorts)[0] == 23 && (*stateWithPorts->pluggedPorts)[1] == 29,
                "Verify parsed ports and plugged arrays");

            auto emptyPorts = Response::Decode(R"({"ok":true,"cmd":"PORT_HOST","ports":{},"plugged":[]})");
            t.Check(emptyPorts.has_value() && emptyPorts->cmd == CommandName::PortHost &&
                    emptyPorts->portHosts.has_value() && emptyPorts->portHosts->empty() &&
                    emptyPorts->pluggedPorts.has_value() && emptyPorts->pluggedPorts->empty(),
                "Empty ports object is engaged and empty");

            // 非法 ports / plugged 类型应拒绝
            t.Check(!Response::Decode(R"({"ok":true,"cmd":"PORT_HOST","ports":[1,2]})").has_value(),
                "Reject non-object ports");
            t.Check(!Response::Decode(R"({"ok":true,"cmd":"PORT_HOST","plugged":"23"})").has_value(),
                "Reject non-array plugged");

            // 旧 APK 返回 unknown_command 走 ADB 回退并保活 BLE
            auto legacyErr = Response::Decode(R"({"ok":false,"cmd":"PORT_HOST","err":"unknown_command"})");
            TransportHealth adbOk{ true, true, 25, {} };
            t.Check(legacyErr.has_value() &&
                    DecideBleFallback(legacyErr, adbOk) == BleFallbackAction::FallbackViaAdbKeepingBle,
                "PORT_HOST unknown_command falls back to ADB keeping BLE alive");
        });

        t.Case("Settings.Global 编解码、45s TTL 与 dumpsys tv_input 硬件插拔解析", [&] {
            t.Check(ParseUptimeSeconds("12345.67 89012.34\n") == 12345, "Parse /proc/uptime integer seconds");
            t.Check(ParseUptimeSeconds("  0.50 1.00") == 0, "Parse zero uptime");
            t.Check(!ParseUptimeSeconds("abc").has_value() && !ParseUptimeSeconds("").has_value(), "Reject invalid uptime");

            // 往返编解码与排序
            std::vector<PortHostLease> leases = {
                { 30, ConnectedHostOS::Mac, "MAC11111", 1000 },
                { 23, ConnectedHostOS::Win, "WIN22222", 1020 },
            };
            std::string encoded = SerializeSettingsGlobal(leases);
            t.Check(encoded == "23:win:WIN22222:1020,30:mac:MAC11111:1000", "Sorted ascending by source");
            t.Check(SerializeSettingsGlobal({}) == "none", "Empty leases serialize to none");

            // TTL = 45s 精确边界：now = 1045 -> 1000 (diff 45) 存活；now = 1046 -> 1000 (diff 46) 过期
            auto live45 = ParseSettingsGlobal(encoded, 1045);
            t.Check(live45.size() == 2, "45s exact boundary stays live");
            auto expired46 = ParseSettingsGlobal(encoded, 1046);
            t.Check(expired46.size() == 1 && expired46[0].source == 23, "46s lease pruned while fresh lease kept");
            // 显示器重启导致 uptime 回绕（lease ts > nowUptime）应判定过期
            auto rebooted = ParseSettingsGlobal(encoded, 500);
            t.Check(rebooted.empty(), "Future timestamps after reboot are pruned");

            // Claim 替换同 hostId 旧端口，Clear(0, hostId) 只清理本机保留远端
            auto moved = ApplyClaimToLeases(live45, 29, ConnectedHostOS::Win, "WIN22222", 1040);
            t.Check(SerializeSettingsGlobal(moved) == "29:win:WIN22222:1040,30:mac:MAC11111:1000",
                "Claim moves hostId from old port 23 to 29 without touching Mac on 30");
            auto cleared = ApplyClearToLeases(moved, 0, "WIN22222", 1041);
            t.Check(SerializeSettingsGlobal(cleared) == "30:mac:MAC11111:1000",
                "Clear(0, winHost) removes Windows lease and preserves Mac lease");

            // dumpsys tv_input 单行与多行格式解析
            std::string dumpsysSingle =
                "mInputStateMap:\n"
                "  com.mitv.tvinput/.HDMIInputService/HW5: state: 0\n"
                "  com.mitv.tvinput/.HDMIInputService/HW6: state: 2\n"
                "  com.mitv.tvinput/.DpInputService/HW9: state: 0\n";
            auto plugged1 = ParseDumpsysTvInput(dumpsysSingle);
            t.Check(plugged1.has_value() && *plugged1 == std::vector<int>({ 23, 29 }),
                "Single-line dumpsys parses HW5(0)=23, HW6(2)=unplugged, HW9(0)=29");

            std::string dumpsysMulti =
                "  com.xiaomi.tv/.HDMIInputService/HW5:\n"
                "    info: TvInputInfo{id=HW5}\n"
                "    state: 2\n"
                "  com.xiaomi.tv/.HDMIInputService/HW6:\n"
                "    state: 0\n"
                "  com.xiaomi.tv/.DpInputService/HW9:\n"
                "    state: 2\n";
            auto plugged2 = ParseDumpsysTvInput(dumpsysMulti);
            t.Check(plugged2.has_value() && *plugged2 == std::vector<int>({ 24 }),
                "Multi-line dumpsys parses only HW6(0)=24");

            t.Check(!ParseDumpsysTvInput("unrelated output").has_value(),
                "Unknown dumpsys returns nullopt");

            // USB-C (30) 永不被 pluggedPorts (23/24/29) 误过滤
            auto osMap = ToPortOsMap(moved, plugged1);
            t.Check(osMap.size() == 2 && osMap.at(29) == ConnectedHostOS::Win && osMap.at(30) == ConnectedHostOS::Mac,
                "USB-C (30) preserved even though pluggedPorts only tracks 23/24/29");
        });

        t.Case("PortHostAttributionEngine：Choice B 粘性归属全状态转移", [&] {
            using Engine = PortHostAttributionEngine;
            using ActionKind = Engine::ActionKind;

            // 1. 规则 3a：Windows 通过 DP 连接，当前信号源为 DP(29) -> 锁定 29 并 Claim
            Engine::Input s1;
            s1.localHostId = "WIN00001";
            s1.localPhysicalLink = DisplayTransportFamily::Dp;
            s1.currentSource = 29;
            s1.pluggedPorts = std::vector<int>{ 29 };
            s1.existingLeases = { { 30, ConnectedHostOS::Mac, "MAC00001", 100 } };
            auto d1 = Engine::Evaluate(s1);
            t.Check(d1.lockedLocalPort == 29 && d1.action == ActionKind::Claim && d1.actionSource == 29 &&
                    d1.displayPortHosts.at(29) == ConnectedHostOS::Win &&
                    d1.displayPortHosts.at(30) == ConnectedHostOS::Mac,
                "Rule 3a locks currentSource DP(29) alongside Mac on USB-C(30)");

            // 2. 规则 2（粘性）：切源到 Mac(30) 后，Windows 仍物理连着 DP -> 必须粘性保持 29 并续租，不抢 30！
            Engine::Input s2 = s1;
            s2.currentSource = 30;
            s2.previousLockedLocalPort = 29;
            s2.previouslyPublishedLease = true;
            auto d2 = Engine::Evaluate(s2);
            t.Check(d2.lockedLocalPort == 29 && d2.action == ActionKind::Claim && d2.actionSource == 29 &&
                    d2.displayPortHosts.at(29) == ConnectedHostOS::Win &&
                    d2.displayPortHosts.at(30) == ConnectedHostOS::Mac,
                "Rule 2 keeps DP(29) sticky even when monitor switches to Mac port 30");

            // 3. 规则 3b：Windows 刚启动时显示器正显示 Mac(30)，尚未锁定，但 30 已被 Mac 占用 -> Dp 候选仅剩 29，立即锁定 29！
            Engine::Input s3;
            s3.localHostId = "WIN00001";
            s3.localPhysicalLink = DisplayTransportFamily::Dp;
            s3.currentSource = 30;
            s3.pluggedPorts = std::vector<int>{ 29 };
            s3.existingLeases = { { 30, ConnectedHostOS::Mac, "MAC00001", 100 } };
            auto d3 = Engine::Evaluate(s3);
            t.Check(d3.lockedLocalPort == 29 && d3.action == ActionKind::Claim && d3.actionSource == 29,
                "Rule 3b locks sole remaining candidate 29 immediately without switching source");

            // 4. 规则 1：拔掉 Windows 线缆（localPhysicalLink == nullopt）-> 清除锁定、发 Clear(0, hostId)，仅展示 Mac
            Engine::Input s4 = s2;
            s4.localPhysicalLink = std::nullopt;
            s4.existingLeases = {
                { 29, ConnectedHostOS::Win, "WIN00001", 100 },
                { 30, ConnectedHostOS::Mac, "MAC00001", 100 },
            };
            auto d4 = Engine::Evaluate(s4);
            t.Check(!d4.lockedLocalPort.has_value() && d4.action == ActionKind::Clear && d4.actionSource == 0 &&
                    !d4.displayPortHosts.contains(29) && d4.displayPortHosts.at(30) == ConnectedHostOS::Mac,
                "Rule 1 clears Windows lease when unplugged and retains remote Mac lease");

            // 5. 换线转移：之前锁定 DP(29)，用户拔掉 DP 改插 HDMI 1(23) -> 旧锁失效并自动锁定唯一已插 HDMI 23，附带 clearPreviousPort=29
            Engine::Input s5;
            s5.localHostId = "WIN00001";
            s5.localPhysicalLink = DisplayTransportFamily::Hdmi;
            s5.currentSource = 30;
            s5.pluggedPorts = std::vector<int>{ 23 };
            s5.previousLockedLocalPort = 29;
            s5.previouslyPublishedLease = true;
            auto d5 = Engine::Evaluate(s5);
            t.Check(d5.lockedLocalPort == 23 && d5.action == ActionKind::Claim && d5.actionSource == 23 &&
                    d5.clearPreviousPort == 29,
                "Re-plugging from DP to HDMI invalidates 29 and locks unique plugged HDMI 23");

            // 6. 歧义保护：HDMI1 & HDMI2 同时插线、当前源在 USB-C(30) 且两口均无其他租约 -> 暂不盲猜
            Engine::Input s6;
            s6.localHostId = "WIN00001";
            s6.localPhysicalLink = DisplayTransportFamily::Hdmi;
            s6.currentSource = 30;
            s6.pluggedPorts = std::vector<int>{ 23, 24 };
            auto d6 = Engine::Evaluate(s6);
            t.Check(!d6.lockedLocalPort.has_value() && d6.action == ActionKind::None,
                "Ambiguous dual-HDMI does not guess blindly");
        });

        t.Case("Wave1 契约：输入源掩码、inputs / portHosts(hostId) 解析与幽灵 USB-C 过滤", [&] {
            using Engine = PortHostAttributionEngine;
            using ActionKind = Engine::ActionKind;

            // #01 掩码辅助：默认 0x07 不含 USB-C；mask==0 按默认处理
            t.Check(kDefaultSupportedInputsMask == 0x07 && kInputMaskUsbc == 0x08, "Default mask is DP|HDMI1|HDMI2");
            t.Check(kDefaultPhysicalSourceIds[0] == 29 && kDefaultPhysicalSourceIds[1] == 23 && kDefaultPhysicalSourceIds[2] == 24,
                "Default physical source ids are 29/23/24");
            t.Check(SourceIdToMaskBit(29) == 1 && SourceIdToMaskBit(23) == 2 && SourceIdToMaskBit(24) == 4 &&
                    SourceIdToMaskBit(30) == 8 && SourceIdToMaskBit(99) == 0,
                "SourceIdToMaskBit maps all sources");
            t.Check(!IsSourceSupportedByMask(30, 0x07) && IsSourceSupportedByMask(23, 0x07), "0x07 excludes USB-C");
            t.Check(!IsSourceSupportedByMask(30, 0) && IsSourceSupportedByMask(29, 0), "mask 0 falls back to 0x07");
            t.Check(IsSourceSupportedByMask(30, 0x0F), "0x0F includes USB-C");

            // inputs 解析
            auto withInputs = Response::Decode(R"({"ok":true,"cmd":"STATE","inputs":[29,23,24,99,29]})");
            t.Check(withInputs.has_value() && withInputs->supportedInputs.has_value() &&
                    *withInputs->supportedInputs == std::vector<int>({ 29, 23, 24 }) &&
                    withInputs->SupportedInputsMask() == 0x07,
                "inputs filters invalid and duplicate ids");
            auto withUsbc = Response::Decode(R"({"ok":true,"cmd":"STATE","inputs":[29,30]})");
            t.Check(withUsbc.has_value() && withUsbc->SupportedInputsMask() == 0x09, "inputs with USB-C yields mask 0x09");
            auto noInputs = Response::Decode(R"({"ok":true,"cmd":"STATE","source":29})");
            t.Check(noInputs.has_value() && !noInputs->supportedInputs.has_value() &&
                    noInputs->SupportedInputsMask() == 0x07,
                "Missing inputs defaults to 0x07");
            t.Check(!Response::Decode(R"({"ok":true,"cmd":"STATE","inputs":"29"})").has_value(), "Reject non-array inputs");

            // #03 ports 带 hostId（"mac:0DDC4E64"）不再解析失败；portHosts 解析 hostId
            auto colonPorts = Response::Decode(R"({"ok":true,"cmd":"STATE","ports":{"23":"mac:0DDC4E64","29":"win"}})");
            t.Check(colonPorts.has_value() && colonPorts->portHosts.has_value() &&
                    colonPorts->portHosts->at(23) == ConnectedHostOS::Mac &&
                    colonPorts->portHosts->at(29) == ConnectedHostOS::Win &&
                    colonPorts->portLeaseDetails.has_value() &&
                    colonPorts->portLeaseDetails->at(23).hostId == "0DDC4E64" &&
                    colonPorts->portLeaseDetails->at(29).hostId.empty(),
                "ports value 'mac:hostId' parses os and hostId");
            auto hostsState = Response::Decode(R"({"ok":true,"cmd":"STATE","portHosts":{"23":"mac:0DDC4E64"}})");
            t.Check(hostsState.has_value() && hostsState->portLeaseDetails.has_value() &&
                    hostsState->portLeaseDetails->at(23).os == ConnectedHostOS::Mac &&
                    hostsState->portLeaseDetails->at(23).hostId == "0DDC4E64" &&
                    hostsState->portHosts.has_value() && hostsState->portHosts->at(23) == ConnectedHostOS::Mac,
                "portHosts parses os and hostId");
            auto leases = LeasesFromBleResponse(*hostsState, 500);
            t.Check(leases.size() == 1 && leases[0].source == 23 && leases[0].hostId == "0DDC4E64" &&
                    leases[0].os == ConnectedHostOS::Mac && leases[0].uptimeSec == 500,
                "LeasesFromBleResponse converts hostId leases");

            // #03 本机自身租约（hostId 相同）不排除自己，防重启 45s TTL 自锁
            Engine::Input own;
            own.localHostId = "WIN00001";
            own.localPhysicalLink = DisplayTransportFamily::Hdmi;
            own.currentSource = 23;
            own.existingLeases = { { 23, ConnectedHostOS::Win, "WIN00001", 100 }, { 24, ConnectedHostOS::Mac, "MAC00001", 100 } };
            auto dOwn = Engine::Evaluate(own);
            t.Check(dOwn.lockedLocalPort == 23 && dOwn.action == ActionKind::Claim,
                "Own-hostId lease on 23 is not treated as peer occupancy");

            // #01 默认 supportedPorts 不含 30：Unknown 族不会把 Windows 归属到 30
            Engine::Input unk;
            unk.localHostId = "WIN00001";
            unk.localPhysicalLink = DisplayTransportFamily::Unknown;
            unk.currentSource = 30;
            unk.pluggedPorts = std::vector<int>{ 29 };
            unk.existingLeases = { { 23, ConnectedHostOS::Mac, "MAC00001", 100 }, { 24, ConnectedHostOS::Mac, "MAC00001", 100 } };
            auto dUnk = Engine::Evaluate(unk);
            t.Check(dUnk.lockedLocalPort == 29 && dUnk.actionSource == 29, "Ghost USB-C 30 never chosen; unique 29 locked");
            unk.currentSource = 30;
            unk.supportedPorts = { 29, 23, 24, 30 };
            unk.pluggedPorts = std::nullopt;
            unk.existingLeases.clear();
            auto dUsbc = Engine::Evaluate(unk);
            t.Check(dUsbc.lockedLocalPort == 30, "Explicit supportedPorts with 30 still allows USB-C");

            // #02 DP 转 HDMI：29 被 Mac 占用 -> 回退 HDMI 1/2
            Engine::Input dpHdmi;
            dpHdmi.localHostId = "WIN00001";
            dpHdmi.localPhysicalLink = DisplayTransportFamily::Dp;
            dpHdmi.currentSource = 23;
            dpHdmi.existingLeases = { { 29, ConnectedHostOS::Mac, "MAC00001", 100 } };
            auto dFall = Engine::Evaluate(dpHdmi);
            t.Check(dFall.lockedLocalPort == 23 && dFall.action == ActionKind::Claim && dFall.actionSource == 23,
                "DP transport falls back to HDMI 1 when DP 29 occupied by Mac");

            // 29 未插线同样回退，且唯一候选才直接锁定
            Engine::Input dpUnplugged;
            dpUnplugged.localHostId = "WIN00001";
            dpUnplugged.localPhysicalLink = DisplayTransportFamily::Dp;
            dpUnplugged.currentSource = 29;
            dpUnplugged.pluggedPorts = std::vector<int>{ 24 };
            auto dFall2 = Engine::Evaluate(dpUnplugged);
            t.Check(dFall2.lockedLocalPort == 24, "DP transport falls back to the only plugged HDMI 2 when DP unplugged");

            // 严格 DP 可用时不回退
            Engine::Input dpStrict;
            dpStrict.localHostId = "WIN00001";
            dpStrict.localPhysicalLink = DisplayTransportFamily::Dp;
            dpStrict.currentSource = 29;
            auto dStrict = Engine::Evaluate(dpStrict);
            t.Check(dStrict.lockedLocalPort == 29, "DP transport keeps strict DP 29 when free");

            // 回退锁定后粘性保持（切到其他主机端口时不抖动）
            Engine::Input dpSticky = dpHdmi;
            dpSticky.currentSource = 29;
            dpSticky.previousLockedLocalPort = 23;
            auto dSticky = Engine::Evaluate(dpSticky);
            t.Check(dSticky.lockedLocalPort == 23 && !dSticky.clearPreviousPort.has_value(),
                "Fallback HDMI lock stays sticky under DP transport");
        });
    }

    void TestBleDiscoveryFreshnessAndSelection(TestRunner& t)
    {
        using namespace BleProtocol;

        auto neverClaimed = [](uint64_t) { return false; };
        auto neverReserved = [](std::string const&) { return false; };

        t.Case("过期缓存免疫：旧 RPA 高 RSSI 不劫持本次扫描，收到新 RPA 立即命中", [&] {
            uint64_t const oldRpa = 0xAA1122334455ULL;
            uint64_t const newRpa = 0xBB6677889900ULL;
            uint64_t const scanStartedMs = 600000ULL;

            std::unordered_map<uint64_t, DiscoveredBleDevice> discovered;
            discovered[oldRpa] = DiscoveredBleDevice{ oldRpa, "A3F91C02", "Redmi G Pro 27U", -45, 1000ULL };

            std::unordered_set<uint64_t> rejected;
            std::unordered_map<uint64_t, uint64_t> failedUntil;

            // 未收到 scanStartedMs 之后的新广播前，必须忽略陈旧缓存
            auto beforeNewAdv = SelectDiscoveredBleAddress(
                discovered, "A3F91C02", oldRpa, scanStartedMs, rejected,
                neverClaimed, neverReserved, failedUntil, scanStartedMs + 50);
            t.Check(!beforeNewAdv.has_value(), "Stale high-RSSI RPA must not be selected before live advertisement");

            // 收到新 RPA 广播（即便 RSSI 低于旧 RPA），必须命中新 RPA
            discovered[newRpa] = DiscoveredBleDevice{ newRpa, "A3F91C02", "Redmi G Pro 27U", -62, 600200ULL };
            auto afterNewAdv = SelectDiscoveredBleAddress(
                discovered, "A3F91C02", oldRpa, scanStartedMs, rejected,
                neverClaimed, neverReserved, failedUntil, 600250ULL);
            t.Check(afterNewAdv.has_value() && *afterNewAdv == newRpa,
                "Fresh lower-RSSI RPA must win over stale high-RSSI RPA");

            // 无 deviceId 的旧版 APK 匹配 preferredAddress 同样校验新鲜度
            auto stalePreferred = SelectDiscoveredBleAddress(
                discovered, "", oldRpa, scanStartedMs, rejected,
                neverClaimed, neverReserved, failedUntil, 600250ULL);
            t.Check(stalePreferred.has_value() && *stalePreferred == newRpa,
                "Stale preferredAddress is skipped in favor of fresh fallback candidate");
        });

        t.Case("同地址存活重连：唯一活跃候选即便处于短期失败降权期也立即选中", [&] {
            uint64_t const liveAddr = 0xCC1122334455ULL;
            uint64_t const scanStartedMs = 700000ULL;

            std::unordered_map<uint64_t, DiscoveredBleDevice> discovered;
            discovered[liveAddr] = DiscoveredBleDevice{ liveAddr, "CB4E64FF", "Redmi G Pro 27U", -58, 700150ULL };

            std::unordered_set<uint64_t> rejected;
            std::unordered_map<uint64_t, uint64_t> failedUntil;
            failedUntil[liveAddr] = scanStartedMs + kFailedAddressDeprioritizeMs;

            auto selected = SelectDiscoveredBleAddress(
                discovered, "CB4E64FF", liveAddr, scanStartedMs, rejected,
                neverClaimed, neverReserved, failedUntil, 700200ULL);
            t.Check(selected.has_value() && *selected == liveAddr,
                "Sole active deprioritized candidate must still be selected immediately");
        });

        t.Case("双活跃候选降权优先：优先选择未处于近期失败降权期的候选，过期后恢复按 RSSI 排序", [&] {
            uint64_t const deprioritizedAddr = 0xDD1122334455ULL;
            uint64_t const healthyAddr = 0xEE6677889900ULL;
            uint64_t const scanStartedMs = 800000ULL;

            std::unordered_map<uint64_t, DiscoveredBleDevice> discovered;
            discovered[deprioritizedAddr] = DiscoveredBleDevice{ deprioritizedAddr, "6834A8E9", "Mon", -48, 800100ULL };
            discovered[healthyAddr] = DiscoveredBleDevice{ healthyAddr, "6834A8E9", "Mon", -65, 800120ULL };

            std::unordered_set<uint64_t> rejected;
            std::unordered_map<uint64_t, uint64_t> failedUntil;
            failedUntil[deprioritizedAddr] = 800000ULL + kFailedAddressDeprioritizeMs;

            // 降权期内：即便 deprioritizedAddr 信号更强，也必须优先选 healthyAddr
            auto duringWindow = SelectDiscoveredBleAddress(
                discovered, "6834A8E9", std::nullopt, scanStartedMs, rejected,
                neverClaimed, neverReserved, failedUntil, 805000ULL);
            t.Check(duringWindow.has_value() && *duringWindow == healthyAddr,
                "Non-deprioritized active candidate must beat stronger recently-failed candidate");

            // 降权期满（nowMs >= until）后恢复按 RSSI 择优
            auto afterWindow = SelectDiscoveredBleAddress(
                discovered, "6834A8E9", std::nullopt, scanStartedMs, rejected,
                neverClaimed, neverReserved, failedUntil, 800000ULL + kFailedAddressDeprioritizeMs);
            t.Check(afterWindow.has_value() && *afterWindow == deprioritizedAddr,
                "After deprioritization expires, stronger RSSI candidate wins again");
        });

        t.Case("过期清理：PruneStaleDiscoveredDevices 精确清理超时条目并保留边界与新鲜条目", [&] {
            std::unordered_map<uint64_t, DiscoveredBleDevice> discovered;
            discovered[0x111111111111ULL] = DiscoveredBleDevice{ 0x111111111111ULL, "AAAAAAAA", "Stale", -50, 10000ULL };
            discovered[0x222222222222ULL] = DiscoveredBleDevice{ 0x222222222222ULL, "BBBBBBBB", "Boundary", -55, 40000ULL };
            discovered[0x333333333333ULL] = DiscoveredBleDevice{ 0x333333333333ULL, "CCCCCCCC", "Fresh", -60, 95000ULL };

            // nowMs = 100000, maxAgeMs = 60000:
            // - 10000 (age 90000 > 60000) -> 清除
            // - 40000 (age 60000 == 60000) -> 保留
            // - 95000 (age 5000 < 60000) -> 保留
            size_t removed = PruneStaleDiscoveredDevices(discovered, 100000ULL, kDiscoveredPruneAgeMs);
            t.Check(removed == 1, "Exactly one stale entry removed");
            t.Check(discovered.find(0x111111111111ULL) == discovered.end(), "Stale entry pruned");
            t.Check(discovered.find(0x222222222222ULL) != discovered.end(), "Exact boundary entry kept");
            t.Check(discovered.find(0x333333333333ULL) != discovered.end(), "Fresh entry kept");
        });
    }

    void TestAudioMixerConfigFirewallAndEngineHelpers(TestRunner& t)
    {
        t.Case("Config 音频混合器持久化默认值与 AudioMuteRecovery 编码/解析边界", [&] {
#ifndef _WIN32
            // 非 Win32 宿主机默认配置回退语义（避免 Windows 本机已有 HKCU 注册表配置干扰单测）
            t.Check(Config::GetAudioExpandedColumn() == 0, "Default AudioExpandedColumn is 0 (mic)");
            t.Check(Config::GetAudioRouterViewMode() == 0, "Default AudioRouterViewMode is 0 (Tape)");
            t.Check(!Config::GetAudioRouterExpanded(), "Default AudioRouterExpanded is false (collapsed)");
            t.Check(Config::GetAudioMicExpanded(), "Default AudioMicExpanded is true");
            t.Check(Config::GetAudioFocusedOutputId().empty(), "Default AudioFocusedOutputId is empty");
            t.Check(Config::ShowAudioMixerInPanel(), "Default ShowAudioMixerInPanel is true");
            t.Check(Config::AutoSpeakerAecEnabled(), "Default AutoSpeakerAecEnabled is true");
#endif

            // AudioRouterViewMode 合法值校验与非法值钳位回 0 (Tape)
            t.Check(Config::ClampAudioRouterViewMode(0) == 0, "Clamp viewMode 0 (Tape)");
            t.Check(Config::ClampAudioRouterViewMode(1) == 1, "Clamp viewMode 1 (Matrix)");
            t.Check(Config::ClampAudioRouterViewMode(2) == 2, "Clamp viewMode 2 (Dial)");
            t.Check(Config::ClampAudioRouterViewMode(-1) == 0, "Invalid -1 falls back to 0 (Tape)");
            t.Check(Config::ClampAudioRouterViewMode(3) == 0, "Invalid 3 falls back to 0 (Tape)");
            t.Check(Config::ClampAudioRouterViewMode(999) == 0, "Invalid 999 falls back to 0 (Tape)");

            // AudioFocusedOutputId 空白/控制字符清理与 127B 截断
            t.Check(Config::SanitizeAudioFocusedOutputId("  win::spk-1 \r\n") == "win::spk-1",
                "Trim whitespace around focused output ID");
            t.Check(Config::SanitizeAudioFocusedOutputId("win::\tspk\n2") == "win::spk2",
                "Strip control chars inside focused output ID");
            t.Check(Config::SanitizeAudioFocusedOutputId("   \t  ").empty(),
                "Whitespace-only focused output ID becomes empty");
            t.Check(Config::SanitizeAudioFocusedOutputId(std::string(200u, 'a')).size() == 127u,
                "Clamp oversized focused output ID to 127 chars");

            std::wstring const epId = L"{0.0.0.00000000}.{8f14e45f-1234-5678-9abc-def012345678}";
            std::wstring const encFalse = Config::EncodeAudioMuteRecovery(epId, false);
            t.Check(encFalse == epId + L"\t0", "Encode unmuted recovery record");
            auto decFalse = Config::ParseAudioMuteRecovery(encFalse);
            t.Check(decFalse.has_value() && decFalse->endpointId == epId && !decFalse->originalMuted,
                "Parse unmuted recovery record");

            std::wstring const encTrue = Config::EncodeAudioMuteRecovery(epId, true);
            t.Check(encTrue == epId + L"\t1", "Encode muted recovery record");
            auto decTrue = Config::ParseAudioMuteRecovery(encTrue);
            t.Check(decTrue.has_value() && decTrue->endpointId == epId && decTrue->originalMuted,
                "Parse muted recovery record");

            // 控制字符清理与非法恢复串拒绝
            t.Check(Config::EncodeAudioMuteRecovery(L"   ", false).empty(), "Reject whitespace-only endpointId");
            std::wstring const encSanitized = Config::EncodeAudioMuteRecovery(L"ep\t1\n2", true);
            auto decSanitized = Config::ParseAudioMuteRecovery(encSanitized);
            t.Check(decSanitized.has_value() && decSanitized->endpointId == L"ep 1 2" && decSanitized->originalMuted,
                "Sanitize tab/newline inside endpointId");

            t.Check(!Config::ParseAudioMuteRecovery(L"").has_value(), "Reject empty recovery string");
            t.Check(!Config::ParseAudioMuteRecovery(L"\t0").has_value(), "Reject missing endpointId");
            t.Check(!Config::ParseAudioMuteRecovery(L"ep\t2").has_value(), "Reject invalid mute flag 2");
            t.Check(!Config::ParseAudioMuteRecovery(L"ep\t0\textra").has_value(), "Reject extra tab column");
            t.Check(!Config::ParseAudioMuteRecovery(L"ep").has_value(), "Reject missing tab separator");

            // AudioSessionMuteRecovery 多行、去重、64 条上限、制表符清洗与非法行拒绝
            std::vector<Config::AudioSessionMuteRecoveryEntry> const sessEntries = {
                { L"ep-1", L"sess-a" },
                { L"ep-2", L"sess-b" },
                { L"ep-1", L"sess-a" },          // 重复项去重
                { L"   ", L"sess-empty-ep" },    // 空端点忽略
                { L"ep-empty-sess", L"\t\r\n" }, // 空会话忽略
                { L"ep\t3\n", L"sess\tc\r" },    // 制表符/换行清洗为空格并修剪首尾空白
            };
            std::wstring const encodedSess = Config::EncodeAudioSessionMuteRecovery(sessEntries);
            auto const parsedSess = Config::ParseAudioSessionMuteRecovery(encodedSess);
            t.Check(parsedSess.size() == 3u, "Session recovery encodes/parses 3 unique sanitized entries");
            t.Check(parsedSess[0] == (Config::AudioSessionMuteRecoveryEntry{ L"ep-1", L"sess-a" }), "Entry 0 exact match");
            t.Check(parsedSess[1] == (Config::AudioSessionMuteRecoveryEntry{ L"ep-2", L"sess-b" }), "Entry 1 exact match");
            t.Check(parsedSess[2] == (Config::AudioSessionMuteRecoveryEntry{ L"ep 3", L"sess c" }), "Entry 2 sanitized match");

            // 64 条上限验证（输入 70 条独立记录 -> 截断为 64 条）
            std::vector<Config::AudioSessionMuteRecoveryEntry> manyEntries;
            for (int i = 0; i < 70; ++i)
            {
                manyEntries.push_back({ L"ep-cap", L"sess-" + std::to_wstring(i) });
            }
            std::wstring const encodedCap = Config::EncodeAudioSessionMuteRecovery(manyEntries);
            auto const parsedCap = Config::ParseAudioSessionMuteRecovery(encodedCap);
            t.Check(parsedCap.size() == Config::kMaxAudioSessionMuteRecoveryEntries && parsedCap.size() == 64u,
                "Session recovery enforces 64-entry cap");
            t.Check(parsedCap.front().sessionId == L"sess-0" && parsedCap.back().sessionId == L"sess-63",
                "Session recovery preserves first 64 entries in order");

            // 非法/空行拒绝与解析去重
            std::wstring const dirtyRaw =
                L"\n"
                L"ep-ok\tsess-1\n"
                L"missing-tab\n"
                L"\tno-endpoint\n"
                L"no-session\t\n"
                L"   \tspace-ep\n"
                L"space-sess\t   \n"
                L"ep-extra\tsess-x\textra-col\n"
                L"ep-cr\rbad\tsess-cr\n"
                L"ep-ok\tsess-1\n"
                L"ep-ok2\tsess-2\n";
            auto const parsedDirty = Config::ParseAudioSessionMuteRecovery(dirtyRaw);
            t.Check(parsedDirty.size() == 2u, "Dirty session recovery skips invalid/duplicate lines");
            t.Check(parsedDirty[0] == (Config::AudioSessionMuteRecoveryEntry{ L"ep-ok", L"sess-1" }), "Dirty valid entry 0");
            t.Check(parsedDirty[1] == (Config::AudioSessionMuteRecoveryEntry{ L"ep-ok2", L"sess-2" }), "Dirty valid entry 1");
            t.Check(Config::ParseAudioSessionMuteRecovery(L"").empty(), "Empty session recovery parses to empty");
        });

        t.Case("FirewallHelper UDP 49530 音频端口匹配（独立规则/合写规则/拒绝 * 通配符）", [&] {
            using namespace MiDisplay::Firewall;

            t.Check(kAudioMediaUdpPort == 49530u, "kAudioMediaUdpPort is 49530");
            t.Check(std::wstring_view(kAudioRuleName) == L"MiDisplay Audio (UDP 49530)", "kAudioRuleName matches spec");

            t.Check(detail::PortSpecContainsPort(L"49530", kAudioMediaUdpPort), "Match single port 49530");
            t.Check(detail::PortSpecContainsPort(L"49527,49530", kAudioMediaUdpPort), "Match comma-separated 49527,49530");
            t.Check(detail::PortSpecContainsPort(L"49527, 49530", kDiscoveryUdpPort), "Match 49527 in spaced list");
            t.Check(detail::PortSpecContainsPort(L"49527-49530", kAudioMediaUdpPort), "Match range 49527-49530");
            t.Check(!detail::PortSpecContainsPort(L"*", kAudioMediaUdpPort), "Reject wildcard *");
            t.Check(!detail::PortSpecContainsPort(L"49527", kAudioMediaUdpPort), "Do not confuse 49527 with 49530");

            // RuleMatchState::AllSatisfied 必须要求 49527 + 49530 + 49528 + 49529 全部放行
            detail::RuleMatchState st{};
            detail::EvaluatePortSpecAgainstMiDisplayPorts(true, false, L"49527", st);
            detail::EvaluatePortSpecAgainstMiDisplayPorts(false, true, L"49528-49529", st);
            t.Check(!st.AllSatisfied(), "Missing UDP 49530 must not satisfy AllSatisfied");

            detail::EvaluatePortSpecAgainstMiDisplayPorts(true, false, L"49530", st);
            t.Check(st.AllSatisfied(), "Adding UDP 49530 satisfies AllSatisfied");

            // 单条 UDP "49527,49530" 规则同时满足发现与音频
            detail::RuleMatchState combined{};
            detail::EvaluatePortSpecAgainstMiDisplayPorts(true, false, L"49527,49530", combined);
            detail::EvaluatePortSpecAgainstMiDisplayPorts(false, true, L"49528,49529", combined);
            t.Check(combined.AllSatisfied(), "Combined UDP 49527,49530 satisfies both UDP requirements");

            // Phase 3: Firewall rule ApplicationName compatibility with midisplayd.exe
            t.Check(detail::IsRuleApplicationCompatibleWithEngine(L""), "Unscoped port rule applies to midisplayd.exe");
            t.Check(detail::IsRuleApplicationCompatibleWithEngine(L"C:\\Users\\Demo\\AppData\\Local\\Programs\\MiDisplay\\midisplayd.exe"),
                "Rule scoped to midisplayd.exe accepted");
            t.Check(detail::IsRuleApplicationCompatibleWithEngine(L"D:/Portable/MIDISPLAYD.EXE"),
                "Rule scoped to MIDISPLAYD.EXE accepted case-insensitively");
            t.Check(!detail::IsRuleApplicationCompatibleWithEngine(L"C:\\Users\\Demo\\AppData\\Local\\Programs\\MiDisplay\\MiDisplay.exe"),
                "Rule scoped to legacy MiDisplay.exe rejected after Phase 3 rename");
            t.Check(!detail::IsRuleApplicationCompatibleWithEngine(L"C:\\Users\\Demo\\AppData\\Local\\Programs\\MiDisplay\\midisplay.exe"),
                "Rule scoped to CLI midisplay.exe rejected");
            t.Check(!detail::IsRuleApplicationCompatibleWithEngine(L"C:\\Windows\\System32\\svchost.exe"),
                "Rule scoped to unrelated binary rejected");
        });

        t.Case("AudioMixerEngine 纯逻辑：SelfWriteEchoGuard、虚拟声卡白名单、探针与抖动缓冲", [&] {
            using namespace AudioMixer;

            // 1. 250ms SelfWriteEchoGuard（±2% 抑制自身回显，窗口外或外部物理旋钮放行）
            SelfWriteEchoGuard guard;
            guard.RecordWrite("ep-1", 60, false, 1000u);
            t.Check(guard.ShouldSuppressCallback("ep-1", 61, false, 1100u), "Suppress within 250ms and <=2% diff");
            t.Check(!guard.ShouldSuppressCallback("ep-1", 70, false, 1100u), "Allow external knob jump >2%");
            t.Check(!guard.ShouldSuppressCallback("ep-1", 60, true, 1100u), "Allow mute state mismatch");
            t.Check(!guard.ShouldSuppressCallback("ep-1", 60, false, 1300u), "Allow after 250ms window expires");

            // 2. 虚拟声卡优先级白名单与端点分类（防社死耳机识别）
            t.Check(MatchVirtualMicRenderPriority("CABLE Input (VB-Audio Virtual Cable)") == 1, "VB-Cable highest priority");
            t.Check(MatchVirtualMicRenderPriority("VoiceMeeter Aux Input (VB-Audio)") == 2, "VoiceMeeter Aux priority 2");
            t.Check(MatchVirtualMicRenderPriority("Line 1 (Virtual Audio Cable)") == 4, "VAC Line 1 matched");
            t.Check(IsVirtualAudioEndpointName("CABLE Input (VB-Audio Virtual Cable)"), "Filter virtual sink from physical list");
            t.Check(!IsVirtualAudioEndpointName("AirPods Pro"), "Do not filter AirPods Pro");

            t.Check(ClassifyWindowsAudioEndpoint(kAudioFormFactorHeadphones, false, "AirPods Pro") == AudioEndpointKind::Headphones,
                "Headphones classified as personal headphone");
            t.Check(ClassifyWindowsAudioEndpoint(kAudioFormFactorHeadset, true, "AirPods Pro Hands-Free") == AudioEndpointKind::HeadsetMic,
                "Headset input classified as HeadsetMic");
            t.Check(ClassifyWindowsAudioEndpoint(kAudioFormFactorDigitalAudioDisplayDevice, false, "Redmi 27U (NVIDIA High Definition Audio)") == AudioEndpointKind::DisplaySpeaker,
                "HDMI/DP display classified as DisplaySpeaker");

            // 3. 60ms LoopbackMuteSurvivabilityProbe
            LoopbackMuteSurvivabilityProbe probe;
            probe.Begin(1000u, 0.2f);
            t.Check(probe.ObserveSample(1020u, 0.0f) == LoopbackMuteSurvivabilityProbe::Verdict::Pending, "Pending at 20ms");
            t.Check(probe.ObserveSample(1065u, 0.0f) == LoopbackMuteSurvivabilityProbe::Verdict::KilledByDriver,
                "Detect driver-coupled mute after 60ms silence");

            probe.Begin(2000u, 0.2f);
            t.Check(probe.ObserveSample(2015u, 0.05f) == LoopbackMuteSurvivabilityProbe::Verdict::Survived,
                "Detect surviving loopback immediately");

            // 4. AdaptiveJitterBuffer：乱序重排 + 防重放 + PLC + 目标水位
            AdaptiveJitterBuffer jb(2u, 240u);
            jb.Reset(true);
            t.Check(jb.TargetLevelMs() == 10.0, "Wired initial target level is 10ms");

            SpscAudioRingBuffer ring(2048u, 2u, 48000.0);
            std::vector<float> tone(240u * 2u, 0.25f);
            auto pcm = FloatToPcm16Le(tone.data(), tone.size());

            AudioUdpFrameHeader h1{};
            h1.seq = 1u; h1.frameSamples = 240u; h1.channels = 2u; h1.captureMonotonicUs = 10000u;
            AudioUdpFrameHeader h3 = h1;
            h3.seq = 3u; h3.captureMonotonicUs = 20000u;

            t.Check(jb.PushPacket(h1, pcm.data(), pcm.size(), 12000u), "Accept seq 1");
            t.Check(!jb.PushPacket(h1, pcm.data(), pcm.size(), 12100u), "Reject replay seq 1");
            t.Check(jb.PushPacket(h3, pcm.data(), pcm.size(), 22000u), "Accept seq 3 with gap at seq 2");

            size_t const written = jb.DrainToRing(ring);
            t.Check(written == 720u, "Drain seq 1 + PLC seq 2 + seq 3 = 720 frames");
            t.Check(jb.PacketLossPermille() > 0, "Packet loss recorded for missing seq 2");
        });
    }
}

int RunBleAndConfigTests(bool verbose = true)
{
    TestRunner runner;
    runner.verbose = verbose;
    TestUuidsAndDeviceShortId(runner);
    TestCommandsAndLineBuffer(runner);
    TestResponseDecodeAndBackoff(runner);
    TestPictureAndDimming(runner);
    TestTransportRouterAndConfig(runner);
    TestPortHostProtocolAndAttribution(runner);
    TestBleDiscoveryFreshnessAndSelection(runner);
    TestAudioMixerConfigFirewallAndEngineHelpers(runner);
    return runner.passed;
}

#ifndef BLE_AND_CONFIG_TESTS_EMBEDDED
int main()
{
    try
    {
        std::cout << "Running Windows BLE Protocol, TransportRouter & Multi-Monitor Config C++20 Tests:\n";
        int count = RunBleAndConfigTests(true);
        std::cout << "All " << count << " test groups passed.\n";
        return 0;
    }
    catch (std::exception const& error)
    {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
}
#endif
