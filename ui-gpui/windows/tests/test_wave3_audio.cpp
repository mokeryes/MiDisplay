#include "bridge_audio.hpp"
#include "ipc_protocol.hpp"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <variant>
#include <vector>

namespace
{

using namespace MiDisplay::GpuiIpc;

// Strict RFC 8259 JSON parser & DOM for exact structural/value assertions.
struct JsonValue
{
    using Object = std::map<std::string, JsonValue>;
    using Array = std::vector<JsonValue>;
    std::variant<std::nullptr_t, bool, int64_t, double, std::string, Array, Object> data{ nullptr };

    bool IsNull() const noexcept { return std::holds_alternative<std::nullptr_t>(data); }
    bool IsBool() const noexcept { return std::holds_alternative<bool>(data); }
    bool IsInt() const noexcept { return std::holds_alternative<int64_t>(data); }
    bool IsDouble() const noexcept { return std::holds_alternative<double>(data); }
    bool IsString() const noexcept { return std::holds_alternative<std::string>(data); }
    bool IsArray() const noexcept { return std::holds_alternative<Array>(data); }
    bool IsObject() const noexcept { return std::holds_alternative<Object>(data); }

    bool AsBool() const { return std::get<bool>(data); }
    int64_t AsInt() const { return std::get<int64_t>(data); }
    double AsDouble() const { return std::get<double>(data); }
    const std::string& AsString() const { return std::get<std::string>(data); }
    const Array& AsArray() const { return std::get<Array>(data); }
    const Object& AsObject() const { return std::get<Object>(data); }

    bool Has(const std::string& key) const
    {
        return IsObject() && AsObject().count(key) != 0u;
    }

    const JsonValue& At(const std::string& key) const
    {
        return AsObject().at(key);
    }
};

class StrictJsonParser
{
public:
    explicit StrictJsonParser(std::string_view input) : s_(input) {}

    std::optional<JsonValue> Parse()
    {
        SkipWs();
        auto val = ParseValue(0);
        if (!val.has_value()) return std::nullopt;
        SkipWs();
        if (pos_ != s_.size()) return std::nullopt;
        return val;
    }

private:
    void SkipWs() noexcept
    {
        while (pos_ < s_.size() && detail::IsJsonWhitespace(s_[pos_]))
        {
            ++pos_;
        }
    }

    std::optional<JsonValue> ParseValue(int depth)
    {
        if (depth > 64 || pos_ >= s_.size()) return std::nullopt;
        char const c = s_[pos_];
        if (c == '{') return ParseObject(depth + 1);
        if (c == '[') return ParseArray(depth + 1);
        if (c == '"')
        {
            auto str = detail::ParseJsonString(s_, pos_);
            if (!str.has_value()) return std::nullopt;
            JsonValue v;
            v.data = std::move(*str);
            return v;
        }
        if (c == 't')
        {
            if (!Consume("true")) return std::nullopt;
            JsonValue v;
            v.data = true;
            return v;
        }
        if (c == 'f')
        {
            if (!Consume("false")) return std::nullopt;
            JsonValue v;
            v.data = false;
            return v;
        }
        if (c == 'n')
        {
            if (!Consume("null")) return std::nullopt;
            return JsonValue{};
        }
        if (c == '-' || (c >= '0' && c <= '9'))
        {
            return ParseNumber();
        }
        return std::nullopt;
    }

    bool Consume(std::string_view lit) noexcept
    {
        if (s_.substr(pos_, lit.size()) != lit) return false;
        pos_ += lit.size();
        return true;
    }

    std::optional<JsonValue> ParseNumber() noexcept
    {
        size_t const startPos = pos_;
        bool neg = false;
        if (s_[pos_] == '-')
        {
            neg = true;
            ++pos_;
        }
        if (pos_ >= s_.size()) return std::nullopt;
        uint64_t mag = 0u;
        bool isFloat = false;
        if (s_[pos_] == '0')
        {
            ++pos_;
            if (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9')
            {
                return std::nullopt;
            }
            if (pos_ < s_.size() && s_[pos_] == '.')
            {
                isFloat = true;
            }
            else if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E'))
            {
                return std::nullopt;
            }
            else if (neg)
            {
                return std::nullopt;
            }
        }
        else if (s_[pos_] >= '1' && s_[pos_] <= '9')
        {
            constexpr uint64_t kMaxPos = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
            constexpr uint64_t kMaxNeg = kMaxPos + 1u;
            uint64_t const limit = neg ? kMaxNeg : kMaxPos;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9')
            {
                uint64_t const digit = static_cast<uint64_t>(s_[pos_] - '0');
                if (mag > (limit - digit) / 10u) return std::nullopt;
                mag = mag * 10u + digit;
                ++pos_;
            }
            if (pos_ < s_.size() && s_[pos_] == '.')
            {
                isFloat = true;
            }
            else if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E'))
            {
                return std::nullopt;
            }
        }
        else
        {
            return std::nullopt;
        }
        if (isFloat)
        {
            ++pos_; // skip '.'
            size_t fracDigits = 0u;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9')
            {
                ++pos_;
                ++fracDigits;
            }
            if (fracDigits == 0u) return std::nullopt;
            if (pos_ < s_.size() && (s_[pos_] == '.' || s_[pos_] == 'e' || s_[pos_] == 'E'))
            {
                return std::nullopt;
            }
            std::string numStr(s_.substr(startPos, pos_ - startPos));
            char* endPtr = nullptr;
            double const dval = std::strtod(numStr.c_str(), &endPtr);
            if (!endPtr || static_cast<size_t>(endPtr - numStr.c_str()) != numStr.size())
            {
                return std::nullopt;
            }
            JsonValue v;
            v.data = dval;
            return v;
        }
        int64_t signedVal = 0;
        if (neg)
        {
            if (mag == static_cast<uint64_t>((std::numeric_limits<int64_t>::max)()) + 1u)
            {
                signedVal = (std::numeric_limits<int64_t>::min)();
            }
            else
            {
                signedVal = -static_cast<int64_t>(mag);
            }
        }
        else
        {
            signedVal = static_cast<int64_t>(mag);
        }
        JsonValue v;
        v.data = signedVal;
        return v;
    }

    std::optional<JsonValue> ParseArray(int depth)
    {
        ++pos_;
        SkipWs();
        JsonValue::Array arr;
        if (pos_ < s_.size() && s_[pos_] == ']')
        {
            ++pos_;
            JsonValue v;
            v.data = std::move(arr);
            return v;
        }
        while (true)
        {
            auto elem = ParseValue(depth);
            if (!elem.has_value()) return std::nullopt;
            arr.push_back(std::move(*elem));
            SkipWs();
            if (pos_ >= s_.size()) return std::nullopt;
            if (s_[pos_] == ',')
            {
                ++pos_;
                SkipWs();
                continue;
            }
            if (s_[pos_] == ']')
            {
                ++pos_;
                JsonValue v;
                v.data = std::move(arr);
                return v;
            }
            return std::nullopt;
        }
    }

    std::optional<JsonValue> ParseObject(int depth)
    {
        ++pos_;
        SkipWs();
        JsonValue::Object obj;
        if (pos_ < s_.size() && s_[pos_] == '}')
        {
            ++pos_;
            JsonValue v;
            v.data = std::move(obj);
            return v;
        }
        while (true)
        {
            auto key = detail::ParseJsonString(s_, pos_);
            if (!key.has_value()) return std::nullopt;
            SkipWs();
            if (pos_ >= s_.size() || s_[pos_] != ':') return std::nullopt;
            ++pos_;
            SkipWs();
            auto val = ParseValue(depth);
            if (!val.has_value()) return std::nullopt;
            if (!obj.emplace(std::move(*key), std::move(*val)).second)
            {
                return std::nullopt; // Reject duplicate object keys.
            }
            SkipWs();
            if (pos_ >= s_.size()) return std::nullopt;
            if (s_[pos_] == ',')
            {
                ++pos_;
                SkipWs();
                continue;
            }
            if (s_[pos_] == '}')
            {
                ++pos_;
                JsonValue v;
                v.data = std::move(obj);
                return v;
            }
            return std::nullopt;
        }
    }

    std::string_view s_;
    size_t pos_{ 0u };
};

JsonValue ParseAudioJson(const AudioStateDto& state, bool expectTrimmed = false)
{
    JsonWriter w;
    bool const trimmed = SerializeAudioSection(w, state);
    assert(trimmed == expectTrimmed);
    auto parsed = StrictJsonParser(w.Str()).Parse();
    assert(parsed.has_value());
    assert(parsed->IsObject());
    return std::move(*parsed);
}

size_t CountUtf8CodePoints(std::string_view s) noexcept
{
    size_t count = 0u;
    size_t i = 0u;
    while (i < s.size())
    {
        unsigned char const b = static_cast<unsigned char>(s[i]);
        if ((b & 0x80u) == 0u) i += 1u;
        else if ((b & 0xE0u) == 0xC0u) i += 2u;
        else if ((b & 0xF0u) == 0xE0u) i += 3u;
        else if ((b & 0xF8u) == 0xF0u) i += 4u;
        else assert(false && "invalid UTF-8 lead byte");
        assert(i <= s.size());
        ++count;
    }
    return count;
}

CommandJson MakeAudioCmd(std::string_view op, uint32_t key = 0u, uint32_t value = 0u)
{
    return CommandJson{ 1u, 100u, 1u, key, 1u, std::string(op), value, {}, {} };
}

struct MockAudioBackend final : IAudioBackend
{
    std::vector<std::string> calls;
    std::optional<bool> failNextOn;
    std::string failOp;

    bool MaybeFail(std::string_view op)
    {
        calls.emplace_back(op);
        if (!failOp.empty() && failOp == op)
        {
            return false;
        }
        if (failNextOn.has_value())
        {
            bool const ok = *failNextOn;
            failNextOn.reset();
            return ok;
        }
        return true;
    }

    bool dialMode{ false };
    bool aecEnabled{ false };
    bool captureKeys{ false };
    bool showInPanel{ false };
    int rescanCount{ 0 };
    std::optional<std::string> calibratedOutput;
    bool calibrationCalled{ false };
    std::string disconnectedOutput;
    int masterMuteToggles{ 0 };
    std::string focusedOutput;
    std::string focusedMic;
    std::string selectedMic;
    std::string lastRouteOutput;
    std::string lastRouteHost;
    bool lastEnableUnmuteHost{ false };
    std::string lastMicToggleId;
    std::string lastMicToggleHost;
    std::string lastHostVolId;
    uint32_t lastHostVol{ 0u };
    std::string lastHostMuteId;
    std::string lastOutputVolId;
    uint32_t lastOutputVol{ 0u };
    std::string lastOutputMuteId;
    std::string lastMicVolId;
    uint32_t lastMicVol{ 0u };
    std::string lastMicMuteId;

    bool SetDialMode(bool dial) override
    {
        if (!MaybeFail("SetDialMode")) return false;
        dialMode = dial;
        return true;
    }
    bool SetAutoSpeakerAec(bool enabled) override
    {
        if (!MaybeFail("SetAutoSpeakerAec")) return false;
        aecEnabled = enabled;
        return true;
    }
    bool SetCaptureVolumeKeys(bool enabled) override
    {
        if (!MaybeFail("SetCaptureVolumeKeys")) return false;
        captureKeys = enabled;
        return true;
    }
    bool SetShowAudioMixerInPanel(bool visible) override
    {
        if (!MaybeFail("SetShowAudioMixerInPanel")) return false;
        showInPanel = visible;
        return true;
    }
    bool RescanAudioDevices() override
    {
        if (!MaybeFail("RescanAudioDevices")) return false;
        ++rescanCount;
        return true;
    }
    bool StartAcousticChirpCalibration(std::optional<std::string> outputGlobalId) override
    {
        if (!MaybeFail("StartAcousticChirpCalibration")) return false;
        calibrationCalled = true;
        calibratedOutput = std::move(outputGlobalId);
        return true;
    }
    bool DisconnectAllOutputRoutes(std::string const& outputGlobalId) override
    {
        if (!MaybeFail("DisconnectAllOutputRoutes")) return false;
        disconnectedOutput = outputGlobalId;
        return true;
    }
    bool ToggleMasterMute() override
    {
        if (!MaybeFail("ToggleMasterMute")) return false;
        ++masterMuteToggles;
        return true;
    }
    bool FocusOutput(std::string const& outputGlobalId) override
    {
        if (!MaybeFail("FocusOutput")) return false;
        focusedOutput = outputGlobalId;
        return true;
    }
    bool FocusMic(std::string const& micGlobalId) override
    {
        if (!MaybeFail("FocusMic")) return false;
        focusedMic = micGlobalId;
        return true;
    }
    bool SelectActiveMic(std::string const& micGlobalId) override
    {
        if (!MaybeFail("SelectActiveMic")) return false;
        selectedMic = micGlobalId;
        return true;
    }
    bool ToggleOutputHostRoute(std::string const& outputGlobalId, std::string const& hostId) override
    {
        if (!MaybeFail("ToggleOutputHostRoute")) return false;
        lastRouteOutput = outputGlobalId;
        lastRouteHost = hostId;
        return true;
    }
    bool EnableOutputHostRoute(
        std::string const& outputGlobalId,
        std::string const& hostId,
        bool unmuteHostIfMuted) override
    {
        if (!MaybeFail("EnableOutputHostRoute")) return false;
        lastRouteOutput = outputGlobalId;
        lastRouteHost = hostId;
        lastEnableUnmuteHost = unmuteHostIfMuted;
        return true;
    }
    bool ToggleMicReceiver(std::string const& micGlobalId, std::string const& hostId) override
    {
        if (!MaybeFail("ToggleMicReceiver")) return false;
        lastMicToggleId = micGlobalId;
        lastMicToggleHost = hostId;
        return true;
    }
    bool SetHostVolume(std::string const& hostId, uint32_t volume) override
    {
        if (!MaybeFail("SetHostVolume")) return false;
        lastHostVolId = hostId;
        lastHostVol = volume;
        return true;
    }
    bool ToggleHostMute(std::string const& hostId) override
    {
        if (!MaybeFail("ToggleHostMute")) return false;
        lastHostMuteId = hostId;
        return true;
    }
    bool SetOutputVolume(std::string const& outputGlobalId, uint32_t volume) override
    {
        if (!MaybeFail("SetOutputVolume")) return false;
        lastOutputVolId = outputGlobalId;
        lastOutputVol = volume;
        return true;
    }
    bool ToggleOutputMute(std::string const& outputGlobalId) override
    {
        if (!MaybeFail("ToggleOutputMute")) return false;
        lastOutputMuteId = outputGlobalId;
        return true;
    }
    bool SetActiveMicVolume(std::string const& micGlobalId, uint32_t volume) override
    {
        if (!MaybeFail("SetActiveMicVolume")) return false;
        lastMicVolId = micGlobalId;
        lastMicVol = volume;
        return true;
    }
    bool ToggleActiveMicMute(std::string const& micGlobalId) override
    {
        if (!MaybeFail("ToggleActiveMicMute")) return false;
        lastMicMuteId = micGlobalId;
        return true;
    }
};

AudioHostSnapshot MakeBaseSnapshot()
{
    AudioHostSnapshot snap{};
    snap.routerViewMode = 1; // Matrix
    snap.showInPanel = true;
    snap.autoSpeakerAec = true;
    snap.aecCurrentlyActive = true;
    snap.captureVolumeKeys = true;
    snap.volumeHookRunning = true;
    snap.virtualMicDeviceName = "MiDisplay Virtual Mic";
    snap.masterTitle = "主音量";
    snap.masterVolume = 62u;
    snap.masterMuted = false;
    snap.activeMicGlobalId = "mic-1";
    snap.micVolume = 78u;
    snap.micMuted = true;

    // Deliberately put Mac peer BEFORE local Windows host to prove slot invariant!
    AudioHostInput mac{};
    mac.hostId = "mac-peer";
    mac.name = "MacBook Pro";
    mac.osLabel = "macOS 27";
    mac.isLocal = false;
    mac.isWindows = false;
    mac.volume = 85u;
    mac.muted = true;
    mac.receivesActiveMic = true;
    mac.captureUnavailableHint = "需要屏幕录制权限";
    snap.hosts.push_back(mac);

    AudioHostInput win{};
    win.hostId = "win-local";
    win.name = "Desktop PC";
    win.osLabel = "Windows 11";
    win.isLocal = true;
    win.isWindows = true;
    win.volume = 120u; // Verify clamping to 100
    win.muted = false;
    win.receivesActiveMic = false;
    snap.hosts.push_back(win);

    AudioOutputInput hp{};
    hp.globalId = "out-hp";
    hp.displayName = "WH-1000XM5";
    hp.kind = "headphones";
    hp.online = true;
    hp.volume = 55u;
    hp.muted = false;
    hp.focused = true;
    hp.suspendedByDisconnect = true;
    hp.hostShortName = "Win";
    hp.local = true;
    hp.routedHostIds = { "win-local", "mac-peer", "unknown-host" };
    hp.effectiveVolumeByHostId = { { "mac-peer", 130u }, { "win-local", 47u } };
    snap.outputs.push_back(hp);

    AudioOutputInput offlineOut{};
    offlineOut.globalId = "out-offline";
    offlineOut.displayName = "Unplugged HDMI";
    offlineOut.kind = "displaySpeaker";
    offlineOut.online = false;
    offlineOut.volume = 40u;
    snap.outputs.push_back(offlineOut);

    AudioOutputInput unrouted{};
    unrouted.globalId = "out-idle";
    unrouted.displayName = "Built-in Speakers";
    unrouted.kind = "builtInSpeaker";
    unrouted.online = true;
    unrouted.volume = 110u;
    unrouted.muted = true;
    unrouted.focused = false;
    unrouted.suspendedByDisconnect = false;
    unrouted.hostShortName = "Mac";
    unrouted.local = false;
    unrouted.effectiveVolumeByHostId = { { "win-local", 22u } };
    snap.outputs.push_back(unrouted);

    AudioMicInput mic1{};
    mic1.globalId = "mic-1";
    mic1.displayName = "USB Condenser";
    mic1.online = true;
    mic1.hostShortName = "Win";
    mic1.volume = 78u;
    mic1.muted = true;
    snap.inputs.push_back(mic1);

    AudioMicInput mic2{};
    mic2.globalId = "mic-2";
    mic2.displayName = "Studio Mic";
    mic2.online = true;
    mic2.hostShortName = "Mac";
    mic2.volume = 45u;
    mic2.muted = true;
    snap.inputs.push_back(mic2);

    AudioMicInput micOff{};
    micOff.globalId = "mic-offline";
    micOff.displayName = "Disconnected Mic";
    micOff.online = false;
    micOff.hostShortName = "Win";
    snap.inputs.push_back(micOff);

    return snap;
}

void TestHostSlotInvariantAndJsonSchema()
{
    StableIdTable ids;
    // Pre-populate unrelated keys to verify StableIdTable interoperability and uniqueness.
    assert(ids.Intern("display:main") != 0u);
    assert(ids.Intern("collab:peer:1") != 0u);

    AudioController ctrl;
    auto snap = MakeBaseSnapshot();
    auto dto = ctrl.BuildState(snap, ids);

    assert(ValidateAudioTrackUniqueness(dto));
    assert(dto.master.id == 0u);
    assert(dto.master.icon == "sound");
    assert(dto.master.name == "主音量");
    assert(dto.master.volume == 62u);
    assert(!dto.master.muted);

    // hosts[0] MUST be Windows (local), hosts[1] MUST be Mac (peer) despite reversed input order.
    assert(dto.hosts[kWindowsHostIndex].has_value());
    assert(dto.hosts[kMacHostIndex].has_value());
    assert(dto.hosts[kWindowsHostIndex]->name == "Desktop PC");
    assert(dto.hosts[kWindowsHostIndex]->icon == "win");
    assert(dto.hosts[kWindowsHostIndex]->volume == 100u);
    assert(dto.hosts[kWindowsHostIndex]->hint == "Windows 11");
    assert(!dto.hosts[kWindowsHostIndex]->muted);
    assert(dto.hosts[kWindowsHostIndex]->bits == 0u);

    assert(dto.hosts[kMacHostIndex]->name == "MacBook Pro");
    assert(dto.hosts[kMacHostIndex]->icon == "mac");
    assert(dto.hosts[kMacHostIndex]->volume == 85u);
    assert(dto.hosts[kMacHostIndex]->hint == "需要屏幕录制权限");
    assert(dto.hosts[kMacHostIndex]->muted);
    assert(dto.hosts[kMacHostIndex]->bits == 0u);

    // Online outputs only: out-hp + out-idle
    assert(dto.outputs.size() == 2u);
    assert(dto.outputs[0].icon == "ear");
    assert(dto.outputs[0].bits == (kWindowsHostBit | kMacHostBit));
    assert(dto.outputs[0].active);
    assert(dto.outputs[0].hint == "耳机断连保护");
    assert(dto.outputs[0].effective.size() == 2u);
    assert(dto.outputs[0].effective[0] == 47u);  // Windows slot
    assert(dto.outputs[0].effective[1] == 100u); // Mac slot clamped from 130

    assert(dto.outputs[1].icon == "laptop");
    assert(dto.outputs[1].bits == 0u);
    assert(dto.outputs[1].volume == 100u);
    assert(dto.outputs[1].muted);
    assert(!dto.outputs[1].active);
    assert(dto.outputs[1].hint == "Mac");
    assert(dto.outputs[1].effective.size() == 2u);
    assert(dto.outputs[1].effective[0] == 22u);
    assert(dto.outputs[1].effective[1] == 0u);

    // Online mics only: mic-1 (active routing on Mac = bit 1), mic-2 (inactive routing, preserves own volume/muted!)
    assert(dto.inputs.size() == 2u);
    assert(dto.inputs[0].active);
    assert(dto.inputs[0].icon == "mic");
    assert(dto.inputs[0].volume == 78u);
    assert(dto.inputs[0].muted);
    assert(dto.inputs[0].bits == kMacHostBit);
    assert(!dto.inputs[1].active);
    assert(dto.inputs[1].volume == 45u);
    assert(dto.inputs[1].muted);
    assert(dto.inputs[1].bits == 0u);
    // Muted active mic forces micLevelPermille to 0.
    assert(dto.micLevelPermille == 0u);
    assert(dto.micHint.empty());

    // Validate strict RFC 8259 JSON structure, micLevel/micHint defaults, and omitted sync key when nullopt.
    JsonValue json = ParseAudioJson(dto);
    assert(!json.Has("sync"));
    assert(json.At("micLevel").IsDouble() && std::fabs(json.At("micLevel").AsDouble() - 0.0) < 1e-6);
    assert(json.At("micHint").AsString().empty());
    assert(json.At("hosts").AsArray().size() == 2u);
    assert(json.At("hosts").AsArray()[0].At("icon").AsString() == "win");
    assert(json.At("hosts").AsArray()[1].At("icon").AsString() == "mac");
    assert(json.At("outputs").AsArray()[0].At("hint").AsString() == "耳机断连保护");
    assert(json.At("outputs").AsArray()[0].At("local").AsBool());
    assert(!json.At("outputs").AsArray()[1].At("local").AsBool());
    assert(!json.At("inputs").AsArray()[0].Has("local"));
    assert(json.At("outputs").AsArray()[0].At("bits").AsInt() == 3);
    assert(json.At("outputs").AsArray()[0].At("effective").AsArray()[0].AsInt() == 47);
    assert(json.At("outputs").AsArray()[0].At("effective").AsArray()[1].AsInt() == 100);
    assert(json.At("master").At("id").AsInt() == 0);
    assert(json.At("bridge").AsString() == "MiDisplay Virtual Mic");
    assert(json.At("tap").AsBool());

    // Verify focusedMicGlobalId decouples Dial focus from active routing, and micLevel/micHint serialize cleanly.
    auto focusedSnap = snap;
    focusedSnap.focusedMicGlobalId = "mic-2";
    focusedSnap.inputs[0].muted = false;
    focusedSnap.micLevelPermille = 642u;
    focusedSnap.micHint = "需安装 VB-Cable 虚拟声卡";
    auto focusedDto = ctrl.BuildState(focusedSnap, ids);
    assert(!focusedDto.inputs[0].active && focusedDto.inputs[0].bits == kMacHostBit);
    assert(focusedDto.inputs[1].active && focusedDto.inputs[1].bits == 0u);
    assert(focusedDto.micLevelPermille == 642u);
    assert(focusedDto.micHint == "需安装 VB-Cable 虚拟声卡");
    {
        JsonWriter rawW;
        SerializeAudioSection(rawW, focusedDto);
        assert(rawW.Str().find("\"micLevel\":0.642") != std::string::npos);
        assert(rawW.Str().find("\"micHint\":\"需安装 VB-Cable 虚拟声卡\"") != std::string::npos);
        JsonValue fj = ParseAudioJson(focusedDto);
        assert(std::fabs(fj.At("micLevel").AsDouble() - 0.642) < 1e-6);
        assert(fj.At("micHint").AsString() == "需安装 VB-Cable 虚拟声卡");
    }

    // Clamping > 1000 -> 1.000, and muted or unrouted forces 0.000.
    focusedSnap.micLevelPermille = 1500u;
    auto clampedDto = ctrl.BuildState(focusedSnap, ids);
    assert(clampedDto.micLevelPermille == 1000u);
    {
        JsonWriter rawW;
        SerializeAudioSection(rawW, clampedDto);
        assert(rawW.Str().find("\"micLevel\":1.000") != std::string::npos);
    }

    focusedSnap.inputs[0].muted = true;
    auto mutedLevelDto = ctrl.BuildState(focusedSnap, ids);
    assert(mutedLevelDto.micLevelPermille == 0u);
    {
        JsonWriter rawW;
        SerializeAudioSection(rawW, mutedLevelDto);
        assert(rawW.Str().find("\"micLevel\":0.000") != std::string::npos);
    }

    focusedSnap.inputs[0].muted = false;
    focusedSnap.hosts[0].receivesActiveMic = false;
    focusedSnap.hosts[1].receivesActiveMic = false;
    auto unroutedLevelDto = ctrl.BuildState(focusedSnap, ids);
    assert(unroutedLevelDto.micLevelPermille == 0u);

    // Fallback focus order when focusedMicGlobalId and activeMicGlobalId are absent: first online mic.
    focusedSnap.focusedMicGlobalId.clear();
    focusedSnap.activeMicGlobalId.clear();
    auto fallbackFocusDto = ctrl.BuildState(focusedSnap, ids);
    assert(fallbackFocusDto.inputs[0].active && !fallbackFocusDto.inputs[1].active);

    // ID stability across rebuilds.
    auto dto2 = ctrl.BuildState(snap, ids);
    assert(dto2.hosts[0]->id == dto.hosts[0]->id);
    assert(dto2.hosts[1]->id == dto.hosts[1]->id);
    assert(dto2.outputs[0].id == dto.outputs[0].id);
    assert(dto2.inputs[0].id == dto.inputs[0].id);

    // Dual-Windows peering: local -> slot 0 ("win"), remote -> slot 1 ("win").
    AudioHostSnapshot winWin{};
    winWin.hosts.push_back(AudioHostInput{ "win-remote", "Laptop Win", "Windows 10", false, true, 50u, false, true, "" });
    winWin.hosts.push_back(AudioHostInput{ "win-self", "Workstation", "Windows 11", true, true, 80u, false, true, "" });
    winWin.inputs.push_back(AudioMicInput{ "m0", "Boom Mic", true, "Win" });
    winWin.activeMicGlobalId = "m0";
    winWin.micVolume = 90u;
    auto wwDto = ctrl.BuildState(winWin, ids);
    assert(ValidateAudioTrackUniqueness(wwDto));
    assert(wwDto.hosts[0]->name == "Workstation" && wwDto.hosts[0]->icon == "win");
    assert(wwDto.hosts[1]->name == "Laptop Win" && wwDto.hosts[1]->icon == "win");
    assert(wwDto.inputs[0].bits == (kWindowsHostBit | kMacHostBit));

    // Only Windows local host -> hosts[1] is null in JSON.
    AudioHostSnapshot soloWin{};
    soloWin.hosts.push_back(AudioHostInput{ "win-self", "Solo PC", "Windows 11", true, true, 70u, false, false, "" });
    auto soloWinJson = ParseAudioJson(ctrl.BuildState(soloWin, ids));
    assert(soloWinJson.At("hosts").AsArray()[0].IsObject());
    assert(soloWinJson.At("hosts").AsArray()[1].IsNull());

    // Only non-Windows host (even if isLocal=true) stays in hosts[1], never hosts[0].
    AudioHostSnapshot loneMac{};
    loneMac.hosts.push_back(AudioHostInput{ "mac-only", "Only Mac", "macOS 27", true, false, 60u, false, false, "" });
    auto loneMacJson = ParseAudioJson(ctrl.BuildState(loneMac, ids));
    assert(loneMacJson.At("hosts").AsArray()[0].IsNull());
    assert(loneMacJson.At("hosts").AsArray()[1].IsObject());
    assert(loneMacJson.At("hosts").AsArray()[1].At("icon").AsString() == "mac");
}

void TestMaxCapacityDeduplicationAndUtf8Truncation()
{
    StableIdTable ids;
    AudioController ctrl;
    AudioHostSnapshot snap{};
    snap.hosts.push_back(AudioHostInput{ "win-a", "Win", "Windows 11", true, true, 100u, false, false, "" });
    snap.hosts.push_back(AudioHostInput{ "mac-b", "Mac", "macOS 27", false, false, 100u, false, false, "" });

    // Build a 120-code-point mixed ASCII + CJK + 4-byte emoji name.
    std::string longName;
    for (int i = 0; i < 40; ++i)
    {
        longName += "A";
        longName += "音";
        longName += "\xF0\x9F\x8E\xA7"; // U+1F3A7 headphones
    }
    assert(CountUtf8CodePoints(longName) == 120u);

    // 35 online outputs (plus 1 duplicate globalId and 3 offline outputs).
    snap.outputs.push_back(AudioOutputInput{ "o-dup", longName, "displaySpeaker", true, 50u, false, false, false, "Win", {}, {} });
    snap.outputs.push_back(AudioOutputInput{ "o-dup", "DuplicateIgnored", "speaker", true, 10u, false, false, false, "Win", {}, {} });
    for (int i = 0; i < 3; ++i)
    {
        snap.outputs.push_back(AudioOutputInput{ "o-off-" + std::to_string(i), "Off", "speaker", false, 50u, false, false, false, "Win", {}, {} });
    }
    for (int i = 0; i < 34; ++i)
    {
        snap.outputs.push_back(AudioOutputInput{
            "o-" + std::to_string(i),
            (i == 0) ? std::string("Bad\xFFName") : ("Out-" + std::to_string(i)),
            (i == 1) ? "unknownKind" : "displaySpeaker",
            true,
            static_cast<uint32_t>(i),
            false,
            false,
            false,
            "Win",
            {},
            {}
        });
    }

    // 35 online inputs (plus 1 duplicate globalId).
    snap.inputs.push_back(AudioMicInput{ "m-dup", longName, true, "Mac" });
    snap.inputs.push_back(AudioMicInput{ "m-dup", "DuplicateMicIgnored", true, "Mac" });
    for (int i = 0; i < 34; ++i)
    {
        snap.inputs.push_back(AudioMicInput{ "m-" + std::to_string(i), "Mic-" + std::to_string(i), true, "Win" });
    }

    auto dto = ctrl.BuildState(snap, ids);
    assert(dto.outputs.size() == 30u);
    assert(dto.inputs.size() == 30u);
    assert(ValidateAudioTrackUniqueness(dto));
    assert(dto.outputs[0].icon == "monitor");
    assert(dto.outputs[2].icon == "speaker");
    assert(CountUtf8CodePoints(dto.outputs[0].name) == 100u);
    assert(CountUtf8CodePoints(dto.inputs[0].name) == 100u);
    assert(dto.outputs[1].name == "Bad\xEF\xBF\xBDName");

    JsonValue json = ParseAudioJson(dto);
    assert(json.At("outputs").AsArray().size() == 30u);
    assert(json.At("inputs").AsArray().size() == 30u);

    // Ensure every non-master ID across hosts, outputs, inputs is non-zero and globally unique.
    std::unordered_set<int64_t> seenIds;
    for (const auto& h : json.At("hosts").AsArray())
    {
        int64_t const id = h.At("id").AsInt();
        assert(id > 0 && seenIds.insert(id).second);
    }
    for (const auto& o : json.At("outputs").AsArray())
    {
        int64_t const id = o.At("id").AsInt();
        assert(id > 0 && seenIds.insert(id).second);
    }
    for (const auto& m : json.At("inputs").AsArray())
    {
        int64_t const id = m.At("id").AsInt();
        assert(id > 0 && seenIds.insert(id).second);
    }
    assert(seenIds.size() == 62u);

    // SerializeAudioSection reports trim=true when DTO exceeds 30 entries manually.
    AudioStateDto oversized = dto;
    AudioTrackDto extra{};
    extra.id = 99999u;
    extra.name = "Extra";
    extra.icon = "speaker";
    oversized.outputs.push_back(extra);
    assert(!ValidateAudioTrackUniqueness(oversized));
    JsonValue trimmedJson = ParseAudioJson(oversized, /*expectTrimmed=*/true);
    assert(trimmedJson.At("outputs").AsArray().size() == 30u);

    // ValidateAudioTrackUniqueness rejects zero ID, duplicate ID, bits > 3, volume > 100.
    AudioStateDto bad = dto;
    bad.outputs[0].id = 0u;
    assert(!ValidateAudioTrackUniqueness(bad));
    bad = dto;
    bad.inputs[0].id = bad.outputs[0].id;
    assert(!ValidateAudioTrackUniqueness(bad));
    bad = dto;
    bad.outputs[0].bits = 4u;
    assert(!ValidateAudioTrackUniqueness(bad));
    bad = dto;
    bad.outputs[0].volume = 101u;
    assert(!ValidateAudioTrackUniqueness(bad));
}

void TestRouterModesTapAndSyncTelemetry()
{
    StableIdTable ids;
    AudioController ctrl;
    auto snap = MakeBaseSnapshot();

    // Tape (0) -> dial=false, Matrix (1) -> dial=false, Dial (2) -> dial=true
    snap.routerViewMode = 0;
    auto tapeDto = ctrl.BuildState(snap, ids);
    assert(!tapeDto.dial);
    assert(!ParseAudioJson(tapeDto).At("dial").AsBool());

    snap.routerViewMode = 1;
    auto matrixDto = ctrl.BuildState(snap, ids);
    assert(!matrixDto.dial);
    assert(!ParseAudioJson(matrixDto).At("dial").AsBool());

    snap.routerViewMode = 2;
    auto dialDto = ctrl.BuildState(snap, ids);
    assert(dialDto.dial);
    assert(ParseAudioJson(dialDto).At("dial").AsBool());

    // tap = captureVolumeKeys && volumeHookRunning (check remaining 3 combinations)
    snap.captureVolumeKeys = true;
    snap.volumeHookRunning = false;
    assert(!ctrl.BuildState(snap, ids).tap);
    snap.captureVolumeKeys = false;
    snap.volumeHookRunning = true;
    assert(!ctrl.BuildState(snap, ids).tap);
    snap.captureVolumeKeys = false;
    snap.volumeHookRunning = false;
    assert(!ctrl.BuildState(snap, ids).tap);

    // Sync telemetry serialization (positive, negative, rustSyncV3/legacy, opus/pcm16/idle, hint)
    snap.sync = AudioSyncInput{
        "rustSyncV3",
        "sync",
        "opus",
        true,
        true,
        -12400,
        350,
        "ok:+12.4ms",
        "多设备含默认输出需虚拟声卡对齐",
    };
    auto syncDto = ctrl.BuildState(snap, ids);
    JsonValue syncJson = ParseAudioJson(syncDto);
    assert(syncJson.Has("sync"));
    const auto& s = syncJson.At("sync");
    assert(s.At("backend").AsString() == "rustSyncV3");
    assert(s.At("mode").AsString() == "sync");
    assert(s.At("codec").AsString() == "opus");
    assert(s.At("secure").AsBool());
    assert(s.At("clockSynced").AsBool());
    assert(s.At("clockOffsetUs").AsInt() == -12400);
    assert(s.At("syncErrorUs").AsInt() == 350);
    assert(s.At("calibration").AsString() == "ok:+12.4ms");
    assert(s.At("hint").AsString() == "多设备含默认输出需虚拟声卡对齐");

    snap.sync = AudioSyncInput{
        "legacy",
        "bypass",
        "idle",
        false,
        false,
        0,
        -110,
        "running",
        "",
    };
    JsonValue legacyJson = ParseAudioJson(ctrl.BuildState(snap, ids));
    const auto& ls = legacyJson.At("sync");
    assert(ls.At("backend").AsString() == "legacy");
    assert(ls.At("mode").AsString() == "bypass");
    assert(ls.At("codec").AsString() == "idle");
    assert(!ls.At("secure").AsBool());
    assert(!ls.At("clockSynced").AsBool());
    assert(ls.At("clockOffsetUs").AsInt() == 0);
    assert(ls.At("syncErrorUs").AsInt() == -110);
    assert(ls.At("calibration").AsString() == "running");
    assert(ls.At("hint").AsString().empty());
}

void TestAllThirteenAudioCommands()
{
    StableIdTable ids;
    AudioController ctrl;
    MockAudioBackend backend;

    auto snap = MakeBaseSnapshot();
    auto dto = ctrl.BuildState(snap, ids);
    uint32_t const winId = dto.hosts[kWindowsHostIndex]->id;
    uint32_t const macId = dto.hosts[kMacHostIndex]->id;
    uint32_t const hpId = dto.outputs[0].id;     // routed to win+mac
    uint32_t const idleId = dto.outputs[1].id;   // unrouted (bits == 0)
    uint32_t const mic1Id = dto.inputs[0].id;    // active
    uint32_t const mic2Id = dto.inputs[1].id;    // inactive
    uint32_t const unknownId = 0xDEADBEEFu;

    // 1. audio.dial
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.dial", 0u, 1u), backend) == "ok" && backend.dialMode);
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.dial", 0u, 0u), backend) == "ok" && !backend.dialMode);
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.dial", 0u, 2u), backend) == "denied");

    // 2. audio.aec
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.aec", 0u, 1u), backend) == "ok" && backend.aecEnabled);
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.aec", 0u, 0u), backend) == "ok" && !backend.aecEnabled);
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.aec", 0u, 2u), backend) == "denied");

    // 3. audio.keys
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.keys", 0u, 1u), backend) == "ok" && backend.captureKeys);
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.keys", 0u, 0u), backend) == "ok" && !backend.captureKeys);
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.keys", 0u, 2u), backend) == "denied");

    // 4. audio.show
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.show", 0u, 1u), backend) == "ok" && backend.showInPanel);
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.show", 0u, 0u), backend) == "ok" && !backend.showInPanel);
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.show", 0u, 2u), backend) == "denied");

    // 5. audio.rescan
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.rescan", 0u, 0u), backend) == "ok" && backend.rescanCount == 1);
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.rescan", 0u, 1u), backend) == "denied" && backend.rescanCount == 1);

    // 6. audio.calibrate (key=0 -> nullopt, specific output -> globalId, unknown/host/mic/value!=0 -> denied)
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.calibrate", 0u, 0u), backend) == "ok");
    assert(backend.calibrationCalled && !backend.calibratedOutput.has_value());
    backend.calibrationCalled = false;
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.calibrate", hpId, 0u), backend) == "ok");
    assert(backend.calibrationCalled && backend.calibratedOutput == std::optional<std::string>("out-hp"));
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.calibrate", unknownId, 0u), backend) == "denied");
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.calibrate", winId, 0u), backend) == "denied");
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.calibrate", mic1Id, 0u), backend) == "denied");
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.calibrate", 0u, 1u), backend) == "denied");

    // 7. audio.disconnect (reject unrouted, accept routed, reject repeat after cleared)
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.disconnect", idleId, 0u), backend) == "denied");
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.disconnect", unknownId, 0u), backend) == "denied");
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.disconnect", winId, 0u), backend) == "denied");
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.disconnect", hpId, 0u), backend) == "ok");
    assert(backend.disconnectedOutput == "out-hp");
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.disconnect", hpId, 0u), backend) == "denied");

    // 8. audio.master
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.master", 0u, 0u), backend) == "ok" && backend.masterMuteToggles == 1);

    // 9. audio.focus (output calls FocusOutput, mic calls FocusMic ONLY with 0 SelectActiveMic, host/unknown denied)
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.focus", idleId, 0u), backend) == "ok");
    assert(backend.focusedOutput == "out-idle");
    backend.calls.clear();
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.focus", mic1Id, 0u), backend) == "ok");
    assert(backend.calls.size() == 1u && backend.calls[0] == "FocusMic");
    assert(backend.focusedMic == "mic-1");
    backend.calls.clear();
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.focus", mic2Id, 0u), backend) == "ok");
    assert(backend.calls.size() == 1u && backend.calls[0] == "FocusMic");
    assert(backend.focusedMic == "mic-2");
    assert(backend.selectedMic.empty()); // Never implicitly activates hardware mic
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.focus", winId, 0u), backend) == "denied");
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.focus", unknownId, 0u), backend) == "denied");

    // Rebuild fresh state for routing/enable/volume/mute tests.
    dto = ctrl.BuildState(snap, ids);

    // 10. audio.route on output
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.route", idleId, winId), backend) == "ok");
    assert(backend.lastRouteOutput == "out-idle" && backend.lastRouteHost == "win-local");
    // Now idleId has win route, so disconnect succeeds!
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.disconnect", idleId, 0u), backend) == "ok");
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.route", idleId, unknownId), backend) == "denied");
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.route", unknownId, winId), backend) == "denied");
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.route", winId, macId), backend) == "denied");

    // 11. audio.enable on output unmutes muted host (mac-peer), then does not unmute again once cleared.
    dto = ctrl.BuildState(snap, ids);
    backend.lastEnableUnmuteHost = false;
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.enable", idleId, macId), backend) == "ok");
    assert(backend.lastRouteOutput == "out-idle" && backend.lastRouteHost == "mac-peer" && backend.lastEnableUnmuteHost);
    backend.lastEnableUnmuteHost = true;
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.enable", idleId, macId), backend) == "ok");
    assert(!backend.lastEnableUnmuteHost);
    // Unmuted host (win-local) passes unmuteHostIfMuted=false.
    backend.lastEnableUnmuteHost = true;
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.enable", idleId, winId), backend) == "ok");
    assert(!backend.lastEnableUnmuteHost);

    // audio.route / audio.enable on mic: direct single ToggleMicReceiver(micId, hostId), 0 SelectActiveMic!
    dto = ctrl.BuildState(snap, ids);
    backend.calls.clear();
    backend.selectedMic.clear();
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.route", mic2Id, macId), backend) == "ok");
    assert(backend.calls.size() == 1u && backend.calls[0] == "ToggleMicReceiver");
    assert(backend.lastMicToggleId == "mic-2" && backend.lastMicToggleHost == "mac-peer");
    assert(backend.selectedMic.empty());

    backend.calls.clear();
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.enable", mic1Id, winId), backend) == "ok");
    assert(backend.calls.size() == 1u && backend.calls[0] == "ToggleMicReceiver");
    assert(backend.lastMicToggleId == "mic-1" && backend.lastMicToggleHost == "win-local");
    assert(backend.selectedMic.empty());

    // ToggleMicReceiver failure propagates "denied".
    dto = ctrl.BuildState(snap, ids);
    backend.failOp = "ToggleMicReceiver";
    backend.calls.clear();
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.route", mic2Id, winId), backend) == "denied");
    assert(backend.calls.size() == 1u && backend.calls[0] == "ToggleMicReceiver");
    backend.failOp.clear();

    // 12. audio.volume (host, output, active mic, inactive mic — 0 SelectActiveMic, >100 rejected)
    dto = ctrl.BuildState(snap, ids);
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.volume", winId, 0u), backend) == "ok");
    assert(backend.lastHostVolId == "win-local" && backend.lastHostVol == 0u);
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.volume", hpId, 100u), backend) == "ok");
    assert(backend.lastOutputVolId == "out-hp" && backend.lastOutputVol == 100u);

    backend.calls.clear();
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.volume", mic1Id, 42u), backend) == "ok");
    assert(backend.calls.size() == 1u && backend.calls[0] == "SetActiveMicVolume");
    assert(backend.lastMicVolId == "mic-1" && backend.lastMicVol == 42u);

    // Inactive mic volume directly calls SetActiveMicVolume with 0 SelectActiveMic.
    backend.calls.clear();
    backend.selectedMic.clear();
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.volume", mic2Id, 66u), backend) == "ok");
    assert(backend.calls.size() == 1u && backend.calls[0] == "SetActiveMicVolume");
    assert(backend.lastMicVolId == "mic-2" && backend.lastMicVol == 66u);
    assert(backend.selectedMic.empty());

    assert(ctrl.HandleCommand(MakeAudioCmd("audio.volume", winId, 101u), backend) == "denied");
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.volume", hpId, 101u), backend) == "denied");
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.volume", mic2Id, 101u), backend) == "denied");
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.volume", unknownId, 50u), backend) == "denied");

    // 13. audio.mute (host, output, active mic, inactive mic — direct ToggleActiveMicMute, 0 SelectActiveMic)
    dto = ctrl.BuildState(snap, ids);
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.mute", winId, 0u), backend) == "ok");
    assert(backend.lastHostMuteId == "win-local");
    // Host win-local is now cached muted=true, so audio.enable reports unmuteHostIfMuted=true.
    backend.lastEnableUnmuteHost = false;
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.enable", idleId, winId), backend) == "ok");
    assert(backend.lastEnableUnmuteHost);

    assert(ctrl.HandleCommand(MakeAudioCmd("audio.mute", hpId, 0u), backend) == "ok");
    assert(backend.lastOutputMuteId == "out-hp");

    backend.calls.clear();
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.mute", mic1Id, 0u), backend) == "ok");
    assert(backend.calls.size() == 1u && backend.calls[0] == "ToggleActiveMicMute");
    assert(backend.lastMicMuteId == "mic-1");

    // Inactive mic mute directly toggles mute without selecting or swallowing mute!
    backend.calls.clear();
    backend.selectedMic.clear();
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.mute", mic2Id, 0u), backend) == "ok");
    assert(backend.calls.size() == 1u && backend.calls[0] == "ToggleActiveMicMute");
    assert(backend.lastMicMuteId == "mic-2");
    assert(backend.selectedMic.empty());

    assert(ctrl.HandleCommand(MakeAudioCmd("audio.mute", mic2Id, 101u), backend) == "denied");
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.mute", unknownId, 0u), backend) == "denied");

    // Unknown op rejected.
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.bogus", 0u, 0u), backend) == "denied");
    assert(ctrl.HandleCommand(MakeAudioCmd("layout.start", 0u, 0u), backend) == "denied");

    // Offline / removed device rejected after next BuildState.
    snap.outputs[0].online = false;
    snap.inputs[1].online = false;
    ctrl.BuildState(snap, ids);
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.volume", hpId, 50u), backend) == "denied");
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.focus", mic2Id, 0u), backend) == "denied");

    // Backend returning false propagates "denied" and keeps cached route bits intact.
    snap.outputs[0].online = true;
    dto = ctrl.BuildState(snap, ids);
    backend.failNextOn = false;
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.disconnect", hpId, 0u), backend) == "denied");
    // Because failure did not clear bits, retry succeeds.
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.disconnect", hpId, 0u), backend) == "ok");
}

void TestPageTwoOutputRouteAndEnableUpdateFocusNoSnapback()
{
    StableIdTable ids;
    AudioController ctrl;
    MockAudioBackend backend;

    AudioHostSnapshot snap = MakeBaseSnapshot();
    // Append 4 more outputs so indices 4 and 5 reside on page 2 (4 outputs per page).
    for (int i = 0; i < 4; ++i)
    {
        AudioOutputInput extra{};
        extra.globalId = "out-p2-" + std::to_string(i);
        extra.displayName = "Page2 Output " + std::to_string(i);
        extra.kind = "displaySpeaker";
        extra.online = true;
        extra.volume = 60u;
        extra.muted = false;
        extra.focused = false;
        extra.hostShortName = "Win";
        snap.outputs.push_back(extra);
    }

    auto applyFocusToSnapshot = [&snap](std::string const& focusedGlobalId) {
        for (auto& out : snap.outputs)
        {
            out.focused = (out.globalId == focusedGlobalId);
        }
    };

    auto dto = ctrl.BuildState(snap, ids);
    assert(dto.outputs.size() == 6u);
    assert(dto.outputs[0].active);
    assert(!dto.outputs[4].active);
    assert(!dto.outputs[5].active);

    uint32_t const winId = dto.hosts[kWindowsHostIndex]->id;
    uint32_t const macId = dto.hosts[kMacHostIndex]->id;
    uint32_t const page2Out0Id = dto.outputs[4].id;
    uint32_t const page2Out1Id = dto.outputs[5].id;

    // 1. audio.route on page-2 output must focus that output so rebuilt snapshot keeps page 2 active.
    backend.focusedOutput.clear();
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.route", page2Out0Id, winId), backend) == "ok");
    assert(backend.lastRouteOutput == "out-p2-2");
    assert(backend.focusedOutput == "out-p2-2");
    applyFocusToSnapshot(backend.focusedOutput);
    auto dtoAfterRoute = ctrl.BuildState(snap, ids);
    assert(!dtoAfterRoute.outputs[0].active);
    assert(dtoAfterRoute.outputs[4].active);

    // 2. audio.enable on another page-2 output must also focus that output.
    backend.focusedOutput.clear();
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.enable", page2Out1Id, macId), backend) == "ok");
    assert(backend.lastRouteOutput == "out-p2-3");
    assert(backend.focusedOutput == "out-p2-3");
    applyFocusToSnapshot(backend.focusedOutput);
    auto dtoAfterEnable = ctrl.BuildState(snap, ids);
    assert(!dtoAfterEnable.outputs[4].active);
    assert(dtoAfterEnable.outputs[5].active);

    // 3. Failed route toggle must not spuriously invoke FocusOutput.
    backend.focusedOutput.clear();
    backend.failOp = "ToggleOutputHostRoute";
    assert(ctrl.HandleCommand(MakeAudioCmd("audio.route", page2Out0Id, winId), backend) == "denied");
    assert(backend.focusedOutput.empty());
    backend.failOp.clear();
}

} // namespace

int main()
{
    TestHostSlotInvariantAndJsonSchema();
    TestMaxCapacityDeduplicationAndUtf8Truncation();
    TestRouterModesTapAndSyncTelemetry();
    TestAllThirteenAudioCommands();
    TestPageTwoOutputRouteAndEnableUpdateFocusNoSnapback();
    std::printf("test_wave3_audio: all 5 suites passed\n");
    return 0;
}
