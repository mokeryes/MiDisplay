#include "ControlRpcDispatcher.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <unordered_set>

namespace MiDisplay::ControlRpc
{
    namespace
    {
        using PeerProtocol::Json::Array;
        using PeerProtocol::Json::Object;
        using PeerProtocol::Json::Value;

        std::string ToLowerAscii(std::string_view sv)
        {
            std::string out(sv);
            for (char& ch : out)
            {
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            }
            return out;
        }

        std::string TrimUtf8(std::string_view sv)
        {
            size_t b = 0;
            size_t e = sv.size();
            while (b < e && (sv[b] == ' ' || sv[b] == '\t' || sv[b] == '\r' || sv[b] == '\n')) ++b;
            while (e > b && (sv[e - 1] == ' ' || sv[e - 1] == '\t' || sv[e - 1] == '\r' || sv[e - 1] == '\n')) --e;
            return std::string(sv.substr(b, e - b));
        }

        bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept
        {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i)
            {
                char ca = a[i];
                char cb = b[i];
                if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
                if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
                if (ca != cb) return false;
            }
            return true;
        }

        bool StartsWithIgnoreCaseAscii(std::string_view text, std::string_view prefix) noexcept
        {
            if (prefix.empty() || text.size() < prefix.size()) return false;
            return EqualsIgnoreCaseAscii(text.substr(0, prefix.size()), prefix);
        }

        std::string_view StripCanonicalPrefix(std::string_view id) noexcept
        {
            size_t const colon = id.find(':');
            if (colon == std::string_view::npos || colon + 1u >= id.size()) return id;
            return id.substr(colon + 1u);
        }

        size_t CountUtf8CodePoints(std::string_view text) noexcept
        {
            size_t count = 0u;
            for (unsigned char ch : text)
            {
                if ((ch & 0xC0u) != 0x80u) ++count;
            }
            return count;
        }

        uint64_t CurrentUtcMs() noexcept
        {
            auto const now = std::chrono::system_clock::now().time_since_epoch();
            return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
        }

        Object BuildCandidatesData(std::vector<DisplayDescriptor> const& candidates)
        {
            Array arr;
            arr.reserve(candidates.size());
            for (auto const& c : candidates)
            {
                Object co;
                co["id"] = Value(c.id);
                co["name"] = Value(c.name);
                co["channel"] = Value(c.channel);
                arr.push_back(Value(std::move(co)));
            }
            Object data;
            data["candidates"] = Value(std::move(arr));
            return data;
        }

        Object MakeErrorObject(RpcError const& err)
        {
            Object dataObj;
            dataObj["code"] = Value(err.machineCode);
            if (err.extraData.has_value() && !err.extraData->empty())
            {
                dataObj["details"] = Value(*err.extraData);
            }

            Object errObj;
            errObj["code"] = Value(err.jsonRpcCode);
            errObj["message"] = Value(err.message);
            errObj["data"] = Value(std::move(dataObj));
            return errObj;
        }

        bool IsAgentReadOnlyAllowed(std::string_view method, Object const& params) noexcept
        {
            if (method == "rpc.hello"
                || method == "daemon.status"
                || method == "daemon.permissions"
                || method == "display.list"
                || method == "display.get"
                || method == "state.snapshot"
                || method == "config.get"
                || method == "config.validate"
                || method == "config.export"
                || method == "events.subscribe"
                || method == "events.unsubscribe")
            {
                return true;
            }
            if (method == "config.migrate")
            {
                auto it = params.find("check_only");
                return (it != params.end() && it->second.IsBool() && it->second.AsBool());
            }
            return false;
        }

        std::string MakeErrorResponse(Value const& idVal, RpcError const& err)
        {
            Object resp;
            resp["jsonrpc"] = Value("2.0");
            resp["id"] = idVal;
            resp["error"] = Value(MakeErrorObject(err));
            return PeerProtocol::Json::Stringify(Value(std::move(resp)));
        }

        std::string MakeResultResponse(Value const& idVal, Value resultVal)
        {
            Object resp;
            resp["jsonrpc"] = Value("2.0");
            resp["id"] = idVal;
            resp["result"] = std::move(resultVal);
            return PeerProtocol::Json::Stringify(Value(std::move(resp)));
        }

        Value const* FindParam(Object const& params, std::string const& key) noexcept
        {
            auto it = params.find(key);
            return (it != params.end()) ? &it->second : nullptr;
        }

        std::optional<std::string> GetOptionalStringParam(Object const& params, std::string const& key)
        {
            auto const* v = FindParam(params, key);
            if (!v || v->IsNull()) return std::nullopt;
            if (!v->IsString()) return std::nullopt;
            return v->AsString();
        }

        std::optional<bool> GetOptionalBoolParam(Object const& params, std::string const& key)
        {
            auto const* v = FindParam(params, key);
            if (!v || !v->IsBool()) return std::nullopt;
            return v->AsBool();
        }

        std::optional<int64_t> GetOptionalIntParam(Object const& params, std::string const& key)
        {
            auto const* v = FindParam(params, key);
            if (!v || !v->IsInt()) return std::nullopt;
            return v->AsInt64();
        }

        // Allowed schema v1 config key prefix/exact validation for Phase 1 config.set
        bool IsKnownConfigKey(std::string_view key) noexcept
        {
            static constexpr std::array<std::string_view, 33> kExactKeys = {
                "daemon.launch_at_login",
                "daemon.startup_mode",
                "daemon.debug_logging",
                "ui.show_dock_icon",
                "ui.theme",
                "ui.appearance",
                "ui.emboss_depth",
                "ui.show_hud",
                "ui.show_monitor_volume_osd",
                "ui.notify_files",
                "ui.notify_devices",
                "ui.panel.show_display_card",
                "ui.panel.show_picture_controls",
                "ui.panel.show_display_power",
                "ui.panel.show_topology_rebuild",
                "ui.panel.show_audio_mixer",
                "displays.selected_id",
                "displays.sync_input_switch",
                "displays.off_host_auto_disconnect",
                "layout.local_seam_warp",
                "peer.lan_discovery_authorized",
                "kvm.enabled",
                "kvm.switch_focus_follow",
                "kvm.toggle_hotkey",
                "clipboard.enabled",
                "clipboard.default_paste_directory",
                "audio.capture_volume_keys",
                "audio.volume_routing_mode",
                "audio.volume_key_target",
                "audio.auto_speaker_aec",
                "audio.router_view_mode",
                "audio.router_expanded",
                "audio.mic_expanded",
            };
            for (auto k : kExactKeys)
            {
                if (key == k) return true;
            }
            static constexpr std::array<std::string_view, 11> kMoreExactKeys = {
                "audio.expanded_column",
                "audio.focused_output_id",
                "hotkeys.capture_brightness_keys",
                "hotkeys.brightness_key_target",
                "hotkeys.brightness_up",
                "hotkeys.brightness_down",
                "hotkeys.input_switch_target",
                "hotkeys.inputs.dp",
                "hotkeys.inputs.hdmi1",
                "hotkeys.inputs.hdmi2",
                "hotkeys.inputs.usbc",
            };
            for (auto k : kMoreExactKeys)
            {
                if (key == k) return true;
            }
            if (key == "engine_overrides.audio_opus_fallback"
                || key == "engine_overrides.kvm_v3"
                || key == "engine_overrides.transfer_v3")
            {
                return true;
            }
            static constexpr std::array<std::string_view, 5> kMapPrefixes = {
                "displays.manual_diagonal_inches.",
                "displays.aliases.",
                "displays.port_host_overrides.",
                "kvm.cross_mouse_speed.",
                "audio.endpoint_acoustic_offsets_ms.",
            };
            for (auto p : kMapPrefixes)
            {
                if (key.size() > p.size() && key.compare(0, p.size(), p) == 0) return true;
            }
            return false;
        }

        std::optional<RpcError> ValidateConfigEntry(std::string const& key, Value const& val)
        {
            auto makeCfgErr = [&](std::string msg) {
                Object extra;
                extra["field"] = Value(key);
                return RpcError::Make(kErrInvalidParams, "INVALID_CONFIG", std::move(msg), std::move(extra));
            };

            if (!IsKnownConfigKey(key))
            {
                return makeCfgErr("Unknown configuration key: " + key);
            }
            if (key == "daemon.startup_mode")
            {
                auto s = val.AsString();
                if (!val.IsString() || (s != "engine_and_tray" && s != "headless"))
                {
                    return makeCfgErr("daemon.startup_mode must be 'engine_and_tray' or 'headless'");
                }
            }
            else if (key == "ui.theme")
            {
                auto s = val.AsString();
                if (!val.IsString() || (s != "glass" && s != "soft"))
                {
                    return makeCfgErr("ui.theme must be 'glass' or 'soft'");
                }
            }
            else if (key == "ui.appearance")
            {
                auto s = val.AsString();
                if (!val.IsString() || (s != "system" && s != "light" && s != "dark"))
                {
                    return makeCfgErr("ui.appearance must be 'system', 'light', or 'dark'");
                }
            }
            else if (key == "ui.emboss_depth")
            {
                if (!val.IsInt() || val.AsInt64() < 0 || val.AsInt64() > 100)
                {
                    return makeCfgErr("ui.emboss_depth must be an integer in 0..100");
                }
            }
            else if (key == "audio.volume_routing_mode")
            {
                auto s = val.AsString();
                if (!val.IsString() || (s != "follow_active_output" && s != "always_cursor_monitor"))
                {
                    return makeCfgErr("audio.volume_routing_mode must be 'follow_active_output' or 'always_cursor_monitor'");
                }
            }
            else if (key == "audio.router_view_mode")
            {
                auto s = val.AsString();
                if (!val.IsString() || (s != "tape" && s != "matrix" && s != "dial"))
                {
                    return makeCfgErr("audio.router_view_mode must be 'tape', 'matrix', or 'dial'");
                }
            }
            else if (key == "audio.expanded_column")
            {
                auto s = val.AsString();
                if (!val.IsString() || (!s.empty() && s != "mic" && s != "hosts" && s != "outputs"))
                {
                    return makeCfgErr("audio.expanded_column must be '', 'mic', 'hosts', or 'outputs'");
                }
            }
            return std::nullopt;
        }
    } // namespace

    SelectorResolution ResolveDisplaySelector(
        std::vector<DisplayDescriptor> const& displays,
        std::string_view rawSelector,
        bool allowAll,
        bool sessionLocked,
        std::string_view selectedId)
    {
        std::string const selector = TrimUtf8(rawSelector);
        if (selector.empty())
        {
            return SelectorResolution{
                {},
                RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Display target selector must not be empty")
            };
        }

        // Step 1: Context shortcut selectors starting with '@'
        if (selector[0] == '@')
        {
            std::string const lower = ToLowerAscii(selector);
            if (lower == "@cursor")
            {
                if (sessionLocked)
                {
                    return SelectorResolution{
                        {},
                        RpcError::Make(kErrTargetResolution, "CURSOR_UNAVAILABLE",
                            "Cursor screen is unavailable while desktop session is locked")
                    };
                }
                for (auto const& d : displays)
                {
                    if (d.isCursorScreen && d.poweredOn)
                    {
                        return SelectorResolution{ { d }, std::nullopt };
                    }
                }
                return SelectorResolution{
                    {},
                    RpcError::Make(kErrTargetResolution, "CURSOR_UNAVAILABLE",
                        "Cursor is not within any active physical display")
                };
            }
            if (lower == "@selected")
            {
                for (auto const& d : displays)
                {
                    if (d.isSelected || (!selectedId.empty() && (d.id == selectedId || d.smartId == selectedId)))
                    {
                        return SelectorResolution{ { d }, std::nullopt };
                    }
                }
                return SelectorResolution{
                    {},
                    RpcError::Make(kErrTargetResolution, "SELECTOR_EMPTY",
                        "No display is currently selected")
                };
            }
            if (lower == "@builtin")
            {
                for (auto const& d : displays)
                {
                    if (d.builtin)
                    {
                        return SelectorResolution{ { d }, std::nullopt };
                    }
                }
                return SelectorResolution{
                    {},
                    RpcError::Make(kErrTargetResolution, "NOT_FOUND",
                        "No built-in display found on this host")
                };
            }
            if (lower == "@all")
            {
                if (!allowAll)
                {
                    return SelectorResolution{
                        {},
                        RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                            "@all selector is not permitted for this operation")
                    };
                }
                if (displays.empty())
                {
                    return SelectorResolution{
                        {},
                        RpcError::Make(kErrTargetResolution, "NOT_FOUND", "No displays available")
                    };
                }
                return SelectorResolution{ displays, std::nullopt };
            }
            return SelectorResolution{
                {},
                RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Unknown shortcut selector: " + selector)
            };
        }

        // Step 2: Exact canonical ID match (id, smartId, rawStableKey, or stripped prefix)
        for (auto const& d : displays)
        {
            if (d.id == selector
                || (!d.smartId.empty() && d.smartId == selector)
                || (!d.rawStableKey.empty() && d.rawStableKey == selector)
                || StripCanonicalPrefix(d.id) == selector
                || (!d.smartId.empty() && StripCanonicalPrefix(d.smartId) == selector))
            {
                return SelectorResolution{ { d }, std::nullopt };
            }
        }

        // Step 3: Unique case-insensitive alias / name / systemName exact match
        {
            std::vector<DisplayDescriptor> matches;
            for (auto const& d : displays)
            {
                if ((!d.alias.empty() && EqualsIgnoreCaseAscii(d.alias, selector))
                    || (!d.name.empty() && EqualsIgnoreCaseAscii(d.name, selector))
                    || (!d.systemName.empty() && EqualsIgnoreCaseAscii(d.systemName, selector)))
                {
                    matches.push_back(d);
                }
            }
            if (matches.size() == 1u)
            {
                return SelectorResolution{ std::move(matches), std::nullopt };
            }
            if (matches.size() >= 2u)
            {
                return SelectorResolution{
                    {},
                    RpcError::Make(kErrTargetResolution, "AMBIGUOUS_TARGET",
                        "Multiple displays match name/alias '" + selector + "'",
                        BuildCandidatesData(matches))
                };
            }
        }

        // Step 4: Unique canonical ID prefix match (minimum 4 chars per Spec §3.1)
        if (selector.size() >= 4u)
        {
            std::vector<DisplayDescriptor> matches;
            for (auto const& d : displays)
            {
                bool const hit =
                    StartsWithIgnoreCaseAscii(d.id, selector)
                    || StartsWithIgnoreCaseAscii(StripCanonicalPrefix(d.id), selector)
                    || (!d.smartId.empty() && StartsWithIgnoreCaseAscii(d.smartId, selector))
                    || (!d.smartId.empty() && StartsWithIgnoreCaseAscii(StripCanonicalPrefix(d.smartId), selector))
                    || (!d.rawStableKey.empty() && StartsWithIgnoreCaseAscii(d.rawStableKey, selector));
                if (hit)
                {
                    matches.push_back(d);
                }
            }
            if (matches.size() == 1u)
            {
                return SelectorResolution{ std::move(matches), std::nullopt };
            }
            if (matches.size() >= 2u)
            {
                return SelectorResolution{
                    {},
                    RpcError::Make(kErrTargetResolution, "AMBIGUOUS_TARGET",
                        "Multiple displays match ID prefix '" + selector + "'",
                        BuildCandidatesData(matches))
                };
            }
        }

        // Step 5: Not found
        return SelectorResolution{
            {},
            RpcError::Make(kErrTargetResolution, "NOT_FOUND",
                "Display target not found: " + selector)
        };
    }

    ControlRpcDispatcher::ControlRpcDispatcher(IControlEngineHost& host)
        : m_host(host)
    {
    }

    void ControlRpcDispatcher::SetEventSink(EventSink sink)
    {
        m_eventSink = std::move(sink);
    }

    void ControlRpcDispatcher::SetStructuredEventSink(StructuredEventSink sink)
    {
        m_structuredEventSink = std::move(sink);
    }

    bool ControlRpcDispatcher::IsValidTopic(std::string_view topic) noexcept
    {
        static constexpr std::array<std::string_view, 13> kTopics = {
            "all", "display", "layout", "peer", "kvm", "clipboard",
            "transfer", "audio", "config", "daemon", "ui", "update", "agent"
        };
        for (auto t : kTopics)
        {
            if (topic == t) return true;
        }
        return false;
    }

    std::optional<std::pair<uint32_t, uint32_t>> ControlRpcDispatcher::ParseInputCode(
        Value const& inputVal,
        bool isSmart)
    {
        if (inputVal.IsInt())
        {
            int64_t const raw = inputVal.AsInt64(-1);
            if (raw <= 0 || raw > 0xFFFF) return std::nullopt;
            return std::pair<uint32_t, uint32_t>{ 0x60u, static_cast<uint32_t>(raw) };
        }
        if (inputVal.IsString())
        {
            std::string const s = ToLowerAscii(TrimUtf8(inputVal.AsString()));
            if (s == "dp" || s == "displayport")
                return std::pair<uint32_t, uint32_t>{ 0x60u, isSmart ? 29u : 15u };
            if (s == "hdmi1" || s == "hdmi-1")
                return std::pair<uint32_t, uint32_t>{ 0x60u, isSmart ? 23u : 17u };
            if (s == "hdmi2" || s == "hdmi-2")
                return std::pair<uint32_t, uint32_t>{ 0x60u, isSmart ? 24u : 18u };
            if (s == "usbc" || s == "usb-c" || s == "typec")
                return std::pair<uint32_t, uint32_t>{ 0x60u, isSmart ? 30u : 27u };
            if (auto parsed = DdcProtocol::Detail::ParseFlexibleU16Token(s))
            {
                if (*parsed > 0u) return std::pair<uint32_t, uint32_t>{ 0x60u, static_cast<uint32_t>(*parsed) };
            }
        }
        return std::nullopt;
    }

    std::optional<ParsedHotkeyCombo> ParseCanonicalHotkeyCombo(std::string_view rawSpec)
    {
        std::string const trimmed = TrimUtf8(rawSpec);
        if (trimmed.empty()) return std::nullopt;

        // Support legacy Win32 "<mods>:<vk>" form emitted by hotkey capture dialogs.
        if (size_t const colon = trimmed.find(':');
            colon != std::string::npos && colon > 0u && colon + 1u < trimmed.size())
        {
            auto parseDec = [](std::string_view s, uint32_t& out) noexcept -> bool {
                uint64_t v = 0u;
                for (char ch : s)
                {
                    if (ch < '0' || ch > '9') return false;
                    v = v * 10u + static_cast<uint64_t>(ch - '0');
                    if (v > 0xFFFFu) return false;
                }
                out = static_cast<uint32_t>(v);
                return true;
            };
            uint32_t mods = 0u;
            uint32_t vk = 0u;
            if (parseDec(std::string_view(trimmed).substr(0u, colon), mods)
                && parseDec(std::string_view(trimmed).substr(colon + 1u), vk))
            {
                if (auto valid = Hotkeys::HotkeyBinding::MakeValid(vk, mods))
                {
                    return ParsedHotkeyCombo{ valid->modifiers, valid->vk };
                }
                return std::nullopt;
            }
        }

        // Split on '+' (handling optional surrounding whitespace like "Ctrl + Alt + K").
        std::vector<std::string> tokens;
        size_t pos = 0u;
        while (pos <= trimmed.size())
        {
            size_t const plus = trimmed.find('+', pos);
            std::string tok = TrimUtf8(
                plus == std::string::npos
                    ? std::string_view(trimmed).substr(pos)
                    : std::string_view(trimmed).substr(pos, plus - pos));
            if (tok.empty()) return std::nullopt;
            tokens.push_back(std::move(tok));
            if (plus == std::string::npos) break;
            pos = plus + 1u;
        }
        if (tokens.empty()) return std::nullopt;

        uint32_t mods = 0u;
        uint32_t vk = 0u;
        bool hasKey = false;

        auto parseKeyToken = [](std::string const& tokLower) -> std::optional<uint32_t> {
            if (tokLower.size() == 1u)
            {
                char const c = tokLower[0];
                if (c >= 'a' && c <= 'z') return static_cast<uint32_t>(c - 'a' + 'A');
                if (c >= '0' && c <= '9') return static_cast<uint32_t>(c);
                switch (c)
                {
                case ';': return Hotkeys::kVkOem1;
                case '=': return Hotkeys::kVkOemPlus;
                case ',': return Hotkeys::kVkOemComma;
                case '-': return Hotkeys::kVkOemMinus;
                case '.': return Hotkeys::kVkOemPeriod;
                case '/': return Hotkeys::kVkOem2;
                case '`': return Hotkeys::kVkOem3;
                case '[': return Hotkeys::kVkOem4;
                case '\\': return Hotkeys::kVkOem5;
                case ']': return Hotkeys::kVkOem6;
                case '\'': return Hotkeys::kVkOem7;
                default: return std::nullopt;
                }
            }
            if (tokLower.size() >= 2u && tokLower[0] == 'f')
            {
                uint32_t fnum = 0u;
                bool ok = true;
                for (size_t i = 1u; i < tokLower.size(); ++i)
                {
                    if (tokLower[i] < '0' || tokLower[i] > '9') { ok = false; break; }
                    fnum = fnum * 10u + static_cast<uint32_t>(tokLower[i] - '0');
                }
                if (ok && fnum >= 1u && fnum <= 24u)
                {
                    return Hotkeys::kVkF1 + (fnum - 1u);
                }
            }
            if (tokLower == "space") return Hotkeys::kVkSpace;
            if (tokLower == "tab") return Hotkeys::kVkTab;
            if (tokLower == "enter" || tokLower == "return") return Hotkeys::kVkReturn;
            if (tokLower == "backspace" || tokLower == "back") return Hotkeys::kVkBack;
            if (tokLower == "insert" || tokLower == "ins") return Hotkeys::kVkInsert;
            if (tokLower == "delete" || tokLower == "del") return Hotkeys::kVkDelete;
            if (tokLower == "home") return Hotkeys::kVkHome;
            if (tokLower == "end") return Hotkeys::kVkEnd;
            if (tokLower == "pageup" || tokLower == "pgup") return Hotkeys::kVkPrior;
            if (tokLower == "pagedown" || tokLower == "pgdn") return Hotkeys::kVkNext;
            if (tokLower == "left") return Hotkeys::kVkLeft;
            if (tokLower == "up") return Hotkeys::kVkUp;
            if (tokLower == "right") return Hotkeys::kVkRight;
            if (tokLower == "down") return Hotkeys::kVkDown;
            if (tokLower == "printscreen" || tokLower == "prtsc") return Hotkeys::kVkSnapshot;
            if (tokLower == "pause") return Hotkeys::kVkPause;
            if (tokLower == "plus" || tokLower == "equal") return Hotkeys::kVkOemPlus;
            if (tokLower == "minus") return Hotkeys::kVkOemMinus;
            return std::nullopt;
        };

        for (auto const& rawTok : tokens)
        {
            std::string const lower = ToLowerAscii(rawTok);
            if (lower == "ctrl" || lower == "control")
            {
                if (hasKey || (mods & Hotkeys::kModControl) != 0u) return std::nullopt;
                mods |= Hotkeys::kModControl;
            }
            else if (lower == "alt" || lower == "option" || lower == "opt")
            {
                if (hasKey || (mods & Hotkeys::kModAlt) != 0u) return std::nullopt;
                mods |= Hotkeys::kModAlt;
            }
            else if (lower == "shift")
            {
                if (hasKey || (mods & Hotkeys::kModShift) != 0u) return std::nullopt;
                mods |= Hotkeys::kModShift;
            }
            else if (lower == "win" || lower == "cmd" || lower == "command" || lower == "super" || lower == "meta")
            {
                if (hasKey || (mods & Hotkeys::kModWin) != 0u) return std::nullopt;
                mods |= Hotkeys::kModWin;
            }
            else
            {
                if (hasKey) return std::nullopt;
                auto parsedVk = parseKeyToken(lower);
                if (!parsedVk.has_value()) return std::nullopt;
                vk = *parsedVk;
                hasKey = true;
            }
        }

        if (!hasKey) return std::nullopt;
        auto valid = Hotkeys::HotkeyBinding::MakeValid(vk, mods);
        if (!valid) return std::nullopt;
        return ParsedHotkeyCombo{ valid->modifiers, valid->vk };
    }

    std::string FormatCanonicalHotkeyCombo(uint32_t win32Modifiers, uint32_t vk)
    {
        auto valid = Hotkeys::HotkeyBinding::MakeValid(vk, win32Modifiers);
        if (!valid) return {};
        std::string out;
        auto append = [&](std::string_view part) {
            if (!out.empty()) out.push_back('+');
            out.append(part);
        };
        if ((valid->modifiers & Hotkeys::kModControl) != 0u) append("Ctrl");
        if ((valid->modifiers & Hotkeys::kModAlt) != 0u) append("Alt");
        if ((valid->modifiers & Hotkeys::kModShift) != 0u) append("Shift");
        if ((valid->modifiers & Hotkeys::kModWin) != 0u) append("Win");
        append(Hotkeys::HotkeyBinding::KeyNameUtf8(valid->vk));
        return out;
    }

    std::string ControlRpcDispatcher::BuildEventNotificationJson(
        uint64_t seq,
        uint64_t tsUtcMs,
        std::string_view topic,
        std::string_view kind,
        bool structural,
        Object payload)
    {
        Object params;
        params["seq"] = Value(seq);
        params["ts_utc_ms"] = Value(tsUtcMs);
        params["topic"] = Value(std::string(topic));
        params["kind"] = Value(std::string(kind));
        params["structural"] = Value(structural);
        params["payload"] = Value(std::move(payload));

        Object notif;
        notif["jsonrpc"] = Value("2.0");
        notif["method"] = Value("event");
        notif["params"] = Value(std::move(params));
        return PeerProtocol::Json::Stringify(Value(std::move(notif)));
    }

    std::string ControlRpcDispatcher::EmitEvent(
        std::string_view topic,
        std::string_view kind,
        bool structural,
        Object payload,
        uint64_t tsUtcMs)
    {
        uint64_t const seq = m_eventSeq.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (structural)
        {
            m_snapshotRevision.fetch_add(1u, std::memory_order_relaxed);
        }
        uint64_t const ts = (tsUtcMs != 0u) ? tsUtcMs : CurrentUtcMs();
        if (m_structuredEventSink)
        {
            std::string const payloadJson = PeerProtocol::Json::Stringify(Value(payload));
            m_structuredEventSink(topic, kind, structural, payloadJson);
        }
        std::string line = BuildEventNotificationJson(seq, ts, topic, kind, structural, std::move(payload));
        if (m_eventSink)
        {
            m_eventSink(line);
        }
        return line;
    }

    MethodDispatchResult ControlRpcDispatcher::DispatchMethod(
        std::string_view method,
        std::string_view paramsJson,
        RequestContext ctx)
    {
        if (ctx.channel == ChannelKind::Agent)
        {
            ctx.effectiveActor = ActorKind::AiAgent;
        }
        if (paramsJson.size() > kMaxFrameBytes)
        {
            auto err = RpcError::Make(kErrInvalidRequest, "INVALID_PARAMS",
                "JSON-RPC params exceed 4 MiB maximum size limit");
            return MethodDispatchResult{ false, PeerProtocol::Json::Stringify(Value(MakeErrorObject(err))), err.jsonRpcCode };
        }
        Object paramsObj;
        if (!paramsJson.empty())
        {
            auto parsed = PeerProtocol::Json::Parse(paramsJson);
            if (!parsed)
            {
                auto err = RpcError::Make(kErrParseError, "INVALID_PARAMS", "Malformed JSON params");
                return MethodDispatchResult{ false, PeerProtocol::Json::Stringify(Value(MakeErrorObject(err))), err.jsonRpcCode };
            }
            if (auto const* obj = parsed->AsObject())
            {
                paramsObj = *obj;
            }
            else if (!parsed->IsNull())
            {
                auto err = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "JSON-RPC params must be an object");
                return MethodDispatchResult{ false, PeerProtocol::Json::Stringify(Value(MakeErrorObject(err))), err.jsonRpcCode };
            }
        }
        std::optional<RpcError> err;
        Value result = HandleMethod(method, paramsObj, ctx, err);
        if (err.has_value())
        {
            return MethodDispatchResult{ false, PeerProtocol::Json::Stringify(Value(MakeErrorObject(*err))), err->jsonRpcCode };
        }
        return MethodDispatchResult{ true, PeerProtocol::Json::Stringify(result), 0 };
    }

    std::optional<std::string> ControlRpcDispatcher::DispatchJson(
        std::string_view requestJson,
        RequestContext ctx)
    {
        // Enforce dual-channel security invariant unconditionally (Spec §§3.2, 4.2)
        if (ctx.channel == ChannelKind::Agent)
        {
            ctx.effectiveActor = ActorKind::AiAgent;
        }

        if (requestJson.size() > kMaxFrameBytes)
        {
            return MakeErrorResponse(
                Value(nullptr),
                RpcError::Make(kErrInvalidRequest, "INVALID_PARAMS",
                    "JSON-RPC frame exceeds 4 MiB maximum size limit"));
        }

        auto parsed = PeerProtocol::Json::Parse(requestJson);
        if (!parsed)
        {
            return MakeErrorResponse(
                Value(nullptr),
                RpcError::Make(kErrParseError, "INVALID_PARAMS", "Malformed JSON request"));
        }

        auto const* root = parsed->AsObject();
        if (!root)
        {
            return MakeErrorResponse(
                Value(nullptr),
                RpcError::Make(kErrInvalidRequest, "INVALID_PARAMS", "JSON-RPC request must be an object"));
        }

        bool const hasId = (root->find("id") != root->end());
        Value const idVal = hasId ? root->at("id") : Value(nullptr);

        auto const* verVal = FindParam(*root, "jsonrpc");
        auto const* methodVal = FindParam(*root, "method");
        if (!verVal || !verVal->IsString() || verVal->AsString() != "2.0"
            || !methodVal || !methodVal->IsString() || methodVal->AsString().empty())
        {
            if (!hasId) return std::nullopt;
            return MakeErrorResponse(
                idVal,
                RpcError::Make(kErrInvalidRequest, "INVALID_PARAMS",
                    "Invalid JSON-RPC 2.0 envelope (requires jsonrpc='2.0' and non-empty method)"));
        }

        Object paramsObj;
        if (auto const* p = FindParam(*root, "params"))
        {
            if (p->IsObject())
            {
                paramsObj = *p->AsObject();
            }
            else if (!p->IsNull())
            {
                if (!hasId) return std::nullopt;
                return MakeErrorResponse(
                    idVal,
                    RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "JSON-RPC params must be an object"));
            }
        }

        std::optional<RpcError> err;
        Value result = HandleMethod(methodVal->AsString(), paramsObj, ctx, err);
        if (!hasId)
        {
            return std::nullopt;
        }
        if (err.has_value())
        {
            return MakeErrorResponse(idVal, *err);
        }
        return MakeResultResponse(idVal, std::move(result));
    }

    Value ControlRpcDispatcher::HandleMethod(
        std::string_view method,
        Object const& params,
        RequestContext const& ctx,
        std::optional<RpcError>& outErr)
    {
        // Enforce centralized fail-closed AgentGate allowlist for Phase 1 (Spec §§3.2, 4.2).
        if ((ctx.channel == ChannelKind::Agent || ctx.effectiveActor == ActorKind::AiAgent)
            && !IsAgentReadOnlyAllowed(method, params))
        {
            outErr = RpcError::Make(
                kErrPermissionDenied,
                "AGENT_GATE_DENIED",
                "AI Agent actor is restricted to read-only operations in Phase 1: " + std::string(method));
            return Value(nullptr);
        }

        if (method == "rpc.hello")
        {
            return HandleRpcHello(params, ctx, outErr);
        }
        if (method == "state.snapshot")
        {
            return HandleStateSnapshot(params, outErr);
        }

        size_t const dot = method.find('.');
        if (dot == std::string_view::npos || dot == 0u || dot + 1u >= method.size())
        {
            outErr = RpcError::Make(kErrMethodNotFound, "INVALID_PARAMS",
                "Unknown JSON-RPC method: " + std::string(method));
            return Value(nullptr);
        }

        std::string_view const domain = method.substr(0, dot);
        std::string_view const action = method.substr(dot + 1u);

        if (domain == "daemon") return HandleDaemonMethod(action, params, ctx, outErr);
        if (domain == "config") return HandleConfigMethod(action, params, ctx, outErr);
        if (domain == "display") return HandleDisplayMethod(action, params, ctx, outErr);
        if (domain == "events") return HandleEventsMethod(action, params, outErr);

        outErr = RpcError::Make(kErrMethodNotFound, "INVALID_PARAMS",
            "Method not implemented in Phase 1: " + std::string(method));
        return Value(nullptr);
    }

    Value ControlRpcDispatcher::HandleRpcHello(
        Object const& params,
        RequestContext const& ctx,
        std::optional<RpcError>& outErr)
    {
        if (auto pv = GetOptionalIntParam(params, "protocol_version"))
        {
            if (*pv != kProtocolVersion)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "Unsupported protocol_version (expected 1)");
                return Value(nullptr);
            }
        }
        auto const st = m_host.GetDaemonStatus();
        Object res;
        res["protocol_version"] = Value(kProtocolVersion);
        res["engine_version"] = Value(st.version);
        res["commit"] = Value(st.commit);
        res["host_id"] = Value(st.hostId);
        res["platform"] = Value("windows");
        res["channel"] = Value(ctx.channel == ChannelKind::Agent ? "agent" : "control");
        res["actor"] = Value(ctx.effectiveActor == ActorKind::AiAgent ? "agent" : "human");
        Array caps;
        for (char const* c : { "daemon", "config", "display", "state.snapshot", "events" })
        {
            caps.push_back(Value(c));
        }
        res["capabilities"] = Value(std::move(caps));
        return Value(std::move(res));
    }

    Value ControlRpcDispatcher::SerializeDaemonStatus(DaemonStatusInfo const& s)
    {
        Object out;
        out["pid"] = Value(static_cast<int64_t>(s.pid));
        out["version"] = Value(s.version);
        out["commit"] = Value(s.commit);
        out["host_id"] = Value(s.hostId);
        out["platform"] = Value("windows");
        out["uptime_s"] = Value(s.uptimeSeconds);
        out["mode"] = Value(s.daemonMode ? "headless" : "engine_and_tray");
        out["no_lan_bind"] = Value(s.noLanBind);
        out["ui_connected"] = Value(s.uiConnected);
        out["config_path"] = Value(s.configPath);
        out["state_path"] = Value(s.statePath);
        out["ipc_path"] = Value(s.ipcPath);
        out["agent_ipc_path"] = Value(s.agentIpcPath);
        out["memory_rss_bytes"] = Value(static_cast<int64_t>(s.memoryRssBytes));

        Object rustCore;
        rustCore["abi_version"] = Value(static_cast<int64_t>(s.coreAbiVersion));
        rustCore["audio_v3"] = Value(s.audioRustV3);
        rustCore["kvm_v3"] = Value(s.kvmRustV3);
        rustCore["transfer_v3"] = Value(s.transferRustV3);
        out["rust_core"] = Value(std::move(rustCore));
        return Value(std::move(out));
    }

    Value ControlRpcDispatcher::HandleDaemonMethod(
        std::string_view action,
        Object const& params,
        RequestContext const& ctx,
        std::optional<RpcError>& outErr)
    {
        if (action == "status")
        {
            return SerializeDaemonStatus(m_host.GetDaemonStatus());
        }
        if (action == "permissions")
        {
            bool const refresh = GetOptionalBoolParam(params, "refresh").value_or(false);
            auto const p = m_host.GetPermissions(refresh);
            Object out;
            out["platform"] = Value("windows");
            out["input_service"] = Value(p.inputServiceState);
            out["firewall_allowed"] = Value(p.firewallAllowed);
            out["bluetooth_ready"] = Value(p.bluetoothReady);
            out["launch_at_login"] = Value(p.launchAtLogin);
            return Value(std::move(out));
        }
        if (action == "stop")
        {
            if (ctx.effectiveActor == ActorKind::AiAgent)
            {
                outErr = RpcError::Make(kErrPermissionDenied, "AGENT_GATE_DENIED",
                    "AI Agent channel is not permitted to stop the daemon");
                return Value(nullptr);
            }
            bool const graceful = GetOptionalBoolParam(params, "graceful").value_or(true);
            bool const restoreDisplays = GetOptionalBoolParam(params, "restore_displays").value_or(true);
            auto outcome = m_host.RequestShutdown(graceful, restoreDisplays);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "Shutdown request failed"));
                return Value(nullptr);
            }
            Object ev;
            ev["graceful"] = Value(graceful);
            ev["restore_displays"] = Value(restoreDisplays);
            EmitEvent("daemon", "daemon.stopping", false, ev);

            Object res;
            res["stopping"] = Value(true);
            res["graceful"] = Value(graceful);
            res["restore_displays"] = Value(restoreDisplays);
            return Value(std::move(res));
        }
        if (action == "restart")
        {
            if (ctx.effectiveActor == ActorKind::AiAgent)
            {
                outErr = RpcError::Make(kErrPermissionDenied, "AGENT_GATE_DENIED",
                    "AI Agent channel is not permitted to restart the daemon");
                return Value(nullptr);
            }
            bool const graceful = GetOptionalBoolParam(params, "graceful").value_or(true);
            bool const restoreDisplays = GetOptionalBoolParam(params, "restore_displays").value_or(true);
            auto outcome = m_host.RequestRestart(graceful, restoreDisplays);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "Restart request failed"));
                return Value(nullptr);
            }
            Object res = outcome.data.value_or(Object{});
            res["restarting"] = Value(true);
            return Value(std::move(res));
        }
        if (action == "open_permission_settings")
        {
            auto kind = GetOptionalStringParam(params, "kind");
            if (!kind || kind->empty())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Missing required parameter: kind");
                return Value(nullptr);
            }
            auto outcome = m_host.OpenPermissionSettings(*kind);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrSessionOrPlatform, "UNSUPPORTED_PLATFORM",
                    "Unable to open permission settings for kind: " + *kind));
                return Value(nullptr);
            }
            Object res;
            res["opened"] = Value(true);
            res["kind"] = Value(*kind);
            return Value(std::move(res));
        }

        outErr = RpcError::Make(kErrMethodNotFound, "INVALID_PARAMS",
            "Unknown daemon method: daemon." + std::string(action));
        return Value(nullptr);
    }

    void ControlRpcDispatcher::MaybeMirrorUiConfigToRegistry(
        std::map<std::string, Value> const& entries)
    {
        static constexpr std::array<char const*, 7> kMirroredKeys = {
            "ui.theme",
            "ui.appearance",
            "ui.emboss_depth",
            "ui.panel.show_picture_controls",
            "ui.panel.show_audio_mixer",
            "ui.panel.show_display_power",
            "ui.panel.show_topology_rebuild",
        };
        bool anyMirroredKey = false;
        for (char const* key : kMirroredKeys)
        {
            if (entries.find(key) != entries.end())
            {
                anyMirroredKey = true;
                break;
            }
        }
        if (!anyMirroredKey) return;

        // Seed from host's current GpuiPreferences so partial config.set never clobbers untouched bits.
        Config::GpuiPreferencesBits bits = m_host.ReadCurrentGpuiPreferences();
        auto applyIf = [&](std::string const& key, auto&& fn) {
            auto it = entries.find(key);
            if (it != entries.end())
            {
                fn(it->second);
            }
        };
        applyIf("ui.theme", [&](Value const& v) {
            bits.soft = (v.AsString() == "soft");
        });
        applyIf("ui.appearance", [&](Value const& v) {
            bits.dark = (v.AsString() == "dark");
        });
        applyIf("ui.emboss_depth", [&](Value const& v) {
            bits.embossDepth = static_cast<uint32_t>(std::clamp<int64_t>(v.AsInt64(50), 0, 100));
        });
        applyIf("ui.panel.show_picture_controls", [&](Value const& v) {
            bits.showPictureControls = v.AsBool(true);
        });
        applyIf("ui.panel.show_audio_mixer", [&](Value const& v) {
            bits.showAudioMixer = v.AsBool(true);
        });
        applyIf("ui.panel.show_display_power", [&](Value const& v) {
            bits.showDisplayPower = v.AsBool(true);
        });
        applyIf("ui.panel.show_topology_rebuild", [&](Value const& v) {
            bits.showTopologyRebuild = v.AsBool(true);
        });

        m_host.MirrorGpuiPreferencesIfNeeded(bits);
    }

    Value ControlRpcDispatcher::HandleConfigMethod(
        std::string_view action,
        Object const& params,
        RequestContext const& ctx,
        std::optional<RpcError>& outErr)
    {
        if (action == "get")
        {
            auto key = GetOptionalStringParam(params, "key");
            if (key && !key->empty())
            {
                return m_host.GetConfigRedacted(*key);
            }
            return m_host.GetConfigRedacted(std::nullopt);
        }
        if (action == "set")
        {
            if (ctx.effectiveActor == ActorKind::AiAgent)
            {
                outErr = RpcError::Make(kErrPermissionDenied, "AGENT_GATE_DENIED",
                    "AI Agent channel cannot mutate config without AgentGate lease");
                return Value(nullptr);
            }
            bool const dryRun = GetOptionalBoolParam(params, "dry_run").value_or(false);
            std::map<std::string, Value> entries;
            if (auto const* entriesVal = FindParam(params, "entries"))
            {
                auto const* entriesObj = entriesVal->AsObject();
                if (!entriesObj || entriesObj->empty())
                {
                    outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                        "config.set requires non-empty 'entries' object");
                    return Value(nullptr);
                }
                entries = *entriesObj;
            }
            else if (auto key = GetOptionalStringParam(params, "key"))
            {
                auto const* val = FindParam(params, "value");
                if (!val)
                {
                    outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                        "config.set with 'key' requires 'value'");
                    return Value(nullptr);
                }
                entries[*key] = *val;
            }
            else
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "config.set requires 'entries' object");
                return Value(nullptr);
            }

            for (auto const& [k, v] : entries)
            {
                if (auto verr = ValidateConfigEntry(k, v))
                {
                    outErr = *verr;
                    return Value(nullptr);
                }
            }

            auto outcome = m_host.SetConfigEntries(entries, dryRun);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "config.set failed"));
                return Value(nullptr);
            }

            Array updatedKeys;
            for (auto const& [k, _] : entries) updatedKeys.push_back(Value(k));

            if (!dryRun)
            {
                MaybeMirrorUiConfigToRegistry(entries);
                Object ev;
                ev["source"] = Value("rpc");
                ev["keys"] = Value(updatedKeys);
                EmitEvent("config", "config.reloaded", false, std::move(ev));
            }

            Object res;
            res["updated"] = Value(std::move(updatedKeys));
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "unset")
        {
            if (ctx.effectiveActor == ActorKind::AiAgent)
            {
                outErr = RpcError::Make(kErrPermissionDenied, "AGENT_GATE_DENIED",
                    "AI Agent channel cannot unset config keys");
                return Value(nullptr);
            }
            auto const* keysVal = FindParam(params, "keys");
            auto const* arr = keysVal ? keysVal->AsArray() : nullptr;
            if (!arr || arr->empty())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "config.unset requires non-empty 'keys' array");
                return Value(nullptr);
            }
            std::vector<std::string> keys;
            keys.reserve(arr->size());
            for (auto const& item : *arr)
            {
                if (!item.IsString() || !IsKnownConfigKey(item.AsString()))
                {
                    outErr = RpcError::Make(kErrInvalidParams, "INVALID_CONFIG",
                        "Invalid or unknown config key in config.unset");
                    return Value(nullptr);
                }
                keys.push_back(item.AsString());
            }
            auto outcome = m_host.UnsetConfigKeys(keys);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "config.unset failed"));
                return Value(nullptr);
            }
            Array unsetArr;
            for (auto const& k : keys) unsetArr.push_back(Value(k));
            Object ev;
            ev["source"] = Value("rpc");
            ev["keys"] = Value(unsetArr);
            EmitEvent("config", "config.reloaded", false, std::move(ev));

            Object res;
            res["unset"] = Value(std::move(unsetArr));
            return Value(std::move(res));
        }
        if (action == "validate")
        {
            auto tomlText = GetOptionalStringParam(params, "toml_text");
            auto outcome = m_host.ValidateConfig(
                tomlText ? std::optional<std::string_view>(*tomlText) : std::nullopt);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrInvalidParams, "INVALID_CONFIG", "Config validation failed"));
                return Value(nullptr);
            }
            return Value(outcome.data.value_or(Object{ { "valid", Value(true) }, { "errors", Value(Array{}) } }));
        }
        if (action == "reload")
        {
            auto outcome = m_host.ReloadConfig();
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrInvalidParams, "INVALID_CONFIG", "Config reload failed"));
                return Value(nullptr);
            }
            Object ev;
            ev["source"] = Value("rpc_reload");
            EmitEvent("config", "config.reloaded", false, std::move(ev));
            Object res;
            res["reloaded"] = Value(true);
            return Value(std::move(res));
        }
        if (action == "export")
        {
            std::string const format = GetOptionalStringParam(params, "format").value_or("toml");
            if (format != "toml" && format != "json")
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "format must be 'toml' or 'json'");
                return Value(nullptr);
            }
            auto outcome = m_host.ExportConfig(format);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "config.export failed"));
                return Value(nullptr);
            }
            return Value(outcome.data.value_or(Object{}));
        }
        if (action == "import")
        {
            if (ctx.effectiveActor == ActorKind::AiAgent)
            {
                outErr = RpcError::Make(kErrPermissionDenied, "AGENT_GATE_DENIED",
                    "AI Agent channel is not permitted to import config");
                return Value(nullptr);
            }
            std::string const format = GetOptionalStringParam(params, "format").value_or("toml");
            auto content = GetOptionalStringParam(params, "content");
            if ((format != "toml" && format != "json") || !content)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "config.import requires format ('toml'|'json') and string content");
                return Value(nullptr);
            }
            bool const replace = GetOptionalBoolParam(params, "replace").value_or(false);
            bool const dryRun = GetOptionalBoolParam(params, "dry_run").value_or(false);
            auto outcome = m_host.ImportConfig(format, *content, replace, dryRun);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrInvalidParams, "INVALID_CONFIG", "config.import failed"));
                return Value(nullptr);
            }
            if (!dryRun)
            {
                Object ev;
                ev["source"] = Value("rpc_import");
                EmitEvent("config", "config.reloaded", false, std::move(ev));
            }
            Object res = outcome.data.value_or(Object{});
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "migrate")
        {
            bool const checkOnly = GetOptionalBoolParam(params, "check_only").value_or(false);
            bool const force = GetOptionalBoolParam(params, "force").value_or(false);
            if (!checkOnly && ctx.effectiveActor == ActorKind::AiAgent)
            {
                outErr = RpcError::Make(kErrPermissionDenied, "AGENT_GATE_DENIED",
                    "AI Agent channel may only run config.migrate with check_only=true");
                return Value(nullptr);
            }
            auto const info = m_host.MigrateLegacyConfig(checkOnly, force);
            Object res;
            res["source"] = Value(info.source);
            res["has_legacy_data"] = Value(info.hasLegacyData);
            res["already_migrated"] = Value(info.alreadyMigrated);
            res["performed_now"] = Value(info.performedNow);
            res["legacy_preserved"] = Value(info.legacyPreserved);
            res["exported_key_count"] = Value(static_cast<int64_t>(info.exportedKeyCount));
            return Value(std::move(res));
        }

        outErr = RpcError::Make(kErrMethodNotFound, "INVALID_PARAMS",
            "Unknown config method: config." + std::string(action));
        return Value(nullptr);
    }

    Value ControlRpcDispatcher::SerializeDisplay(DisplayDescriptor const& d)
    {
        Object out;
        out["id"] = Value(d.id);
        if (!d.smartId.empty()) out["smart_id"] = Value(d.smartId);
        out["name"] = Value(d.name);
        if (!d.alias.empty()) out["alias"] = Value(d.alias);
        if (!d.systemName.empty()) out["system_name"] = Value(d.systemName);
        out["builtin"] = Value(d.builtin);
        out["online"] = Value(d.online);
        out["powered_on"] = Value(d.poweredOn);
        out["selected"] = Value(d.isSelected);
        out["cursor_screen"] = Value(d.isCursorScreen);
        out["smart"] = Value(d.isSmart);
        out["ddc"] = Value(d.isDdc);
        out["has_ble_token"] = Value(d.hasBleToken); // NEVER echo raw BLE token (Spec §4.3)
        out["channel"] = Value(d.channel);
        out["brightness"] = Value(d.brightness);
        out["contrast"] = Value(d.contrast);
        out["volume"] = Value(d.volume);
        out["muted"] = Value(d.muted);
        if (d.activeSource.has_value()) out["active_source"] = Value(*d.activeSource);
        out["picture_mode"] = Value(d.pictureMode);
        out["local_dimming"] = Value(d.localDimming);
        out["rotation_degrees"] = Value(d.rotationDegrees);
        out["width_px"] = Value(d.widthPx);
        out["height_px"] = Value(d.heightPx);
        out["refresh_hz"] = Value(d.refreshHz);
        out["hidpi"] = Value(d.hidpi);

        Array portsArr;
        for (auto const& p : d.ports)
        {
            Object po;
            po["opcode"] = Value(static_cast<int64_t>(p.opcode));
            po["code"] = Value(static_cast<int64_t>(p.code));
            po["label"] = Value(p.label);
            po["host"] = Value(p.host);
            po["active"] = Value(p.active);
            po["detected"] = Value(p.detected);
            portsArr.push_back(Value(std::move(po)));
        }
        out["ports"] = Value(std::move(portsArr));

        Array modesArr;
        for (auto const& m : d.modes)
        {
            Object mo;
            mo["mode_id"] = Value(static_cast<int64_t>(m.modeId));
            mo["width"] = Value(m.width);
            mo["height"] = Value(m.height);
            mo["hz"] = Value(m.hz);
            mo["hidpi"] = Value(m.hidpi);
            mo["current"] = Value(m.current);
            modesArr.push_back(Value(std::move(mo)));
        }
        out["modes"] = Value(std::move(modesArr));
        return Value(std::move(out));
    }

    Value ControlRpcDispatcher::HandleDisplayMethod(
        std::string_view action,
        Object const& params,
        RequestContext const& ctx,
        std::optional<RpcError>& outErr)
    {
        auto const displays = m_host.ListDisplays();
        std::string const selectedId = m_host.SelectedDisplayId();
        bool const locked = m_host.IsSessionLocked();

        if (action == "list")
        {
            Array arr;
            arr.reserve(displays.size());
            for (auto const& d : displays) arr.push_back(SerializeDisplay(d));
            Object res;
            res["selected_id"] = Value(selectedId);
            res["displays"] = Value(std::move(arr));
            return Value(std::move(res));
        }

        if (action == "get")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            if (!targetStr)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "display.get requires 'target'");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, /*allowAll=*/false, locked, selectedId);
            if (!resolved.Ok())
            {
                outErr = *resolved.error;
                return Value(nullptr);
            }
            return SerializeDisplay(resolved.targets.front());
        }

        if (action == "refresh")
        {
            std::optional<std::string> resolvedId;
            if (auto targetStr = GetOptionalStringParam(params, "target"))
            {
                auto resolved = ResolveDisplaySelector(displays, *targetStr, /*allowAll=*/true, locked, selectedId);
                if (!resolved.Ok())
                {
                    outErr = *resolved.error;
                    return Value(nullptr);
                }
                if (resolved.targets.size() == 1u) resolvedId = resolved.targets.front().id;
            }
            auto outcome = m_host.RefreshDisplays(
                resolvedId ? std::optional<std::string_view>(*resolvedId) : std::nullopt);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.refresh failed"));
                return Value(nullptr);
            }
            Object res;
            res["refreshed"] = Value(true);
            return Value(std::move(res));
        }

        if (action == "select")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            if (!targetStr)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "display.select requires 'target'");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, /*allowAll=*/false, locked, selectedId);
            if (!resolved.Ok())
            {
                outErr = *resolved.error;
                return Value(nullptr);
            }
            auto const& target = resolved.targets.front();
            auto outcome = m_host.SelectDisplay(target);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.select failed"));
                return Value(nullptr);
            }
            Object ev;
            ev["display_id"] = Value(target.id);
            EmitEvent("display", "display.selected_changed", false, std::move(ev));

            Object res;
            res["selected_id"] = Value(target.id);
            return Value(std::move(res));
        }

        if (action == "set_brightness")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            if (!targetStr)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "display.set_brightness requires 'target'");
                return Value(nullptr);
            }
            auto valOpt = GetOptionalIntParam(params, "value");
            auto deltaOpt = GetOptionalIntParam(params, "delta");
            if (!valOpt.has_value() && !deltaOpt.has_value())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display.set_brightness requires integer 'value' (0..100) or 'delta'");
                return Value(nullptr);
            }
            if (valOpt.has_value() && (*valOpt < 0 || *valOpt > 100))
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "brightness value must be in 0..100");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, /*allowAll=*/true, locked, selectedId);
            if (!resolved.Ok())
            {
                outErr = *resolved.error;
                return Value(nullptr);
            }

            Array applied;
            for (auto const& t : resolved.targets)
            {
                int const next = valOpt.has_value()
                    ? static_cast<int>(*valOpt)
                    : std::clamp<int>(t.brightness + static_cast<int>(*deltaOpt), 0, 100);
                auto outcome = m_host.SetDisplayBrightness(t, next);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED",
                        "Failed to set brightness on " + t.id));
                    return Value(nullptr);
                }
                Object item;
                item["display_id"] = Value(t.id);
                item["brightness"] = Value(next);
                applied.push_back(Value(item));

                item["source"] = Value(ctx.effectiveActor == ActorKind::AiAgent ? "agent" : "rpc");
                EmitEvent("display", "display.brightness_changed", false, std::move(item));
            }
            Object res;
            res["applied"] = Value(std::move(applied));
            return Value(std::move(res));
        }

        if (action == "set_power")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            auto onOpt = GetOptionalBoolParam(params, "on");
            if (!targetStr || !onOpt.has_value())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display.set_power requires 'target' and boolean 'on'");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, /*allowAll=*/false, locked, selectedId);
            if (!resolved.Ok())
            {
                outErr = *resolved.error;
                return Value(nullptr);
            }
            auto const& target = resolved.targets.front();
            if (!*onOpt && !m_host.IsPeerControlConnected())
            {
                int activeCount = 0;
                for (auto const& d : displays)
                {
                    if (d.poweredOn) ++activeCount;
                }
                if (activeCount < 2 && target.poweredOn)
                {
                    outErr = RpcError::Make(kErrConflict, "CONFLICT",
                        "Refusing to power off the last active local display (anti-zero-screen protection)");
                    return Value(nullptr);
                }
            }
            auto outcome = m_host.SetDisplayPower(target, *onOpt);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED",
                    "display.set_power failed"));
                return Value(nullptr);
            }
            Object ev;
            ev["display_id"] = Value(target.id);
            ev["powered_on"] = Value(*onOpt);
            EmitEvent("display", "display.power_changed", false, ev);
            return Value(std::move(ev));
        }

        if (action == "wake_all")
        {
            auto outcome = m_host.WakeAllDisplays();
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.wake_all failed"));
                return Value(nullptr);
            }
            EmitEvent("display", "display.woke_all", false, Object{});
            Object res;
            res["woken"] = Value(true);
            return Value(std::move(res));
        }

        if (action == "set_input")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            auto const* inputVal = FindParam(params, "input");
            if (!targetStr || !inputVal)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display.set_input requires 'target' and 'input'");
                return Value(nullptr);
            }
            bool const syncAll = GetOptionalBoolParam(params, "sync").value_or(false);
            auto resolved = ResolveDisplaySelector(displays, *targetStr, /*allowAll=*/true, locked, selectedId);
            if (!resolved.Ok())
            {
                outErr = *resolved.error;
                return Value(nullptr);
            }
            Array applied;
            for (auto const& t : resolved.targets)
            {
                auto parsedInput = ParseInputCode(*inputVal, t.isSmart);
                if (!parsedInput)
                {
                    outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid input source value");
                    return Value(nullptr);
                }
                auto outcome = m_host.SetDisplayInput(t, parsedInput->first, parsedInput->second, syncAll);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED",
                        "display.set_input failed on " + t.id));
                    return Value(nullptr);
                }
                Object item;
                item["display_id"] = Value(t.id);
                item["opcode"] = Value(static_cast<int64_t>(parsedInput->first));
                item["code"] = Value(static_cast<int64_t>(parsedInput->second));
                applied.push_back(Value(item));
                EmitEvent("display", "display.input_changed", false, std::move(item));
            }
            Object res;
            res["applied"] = Value(std::move(applied));
            return Value(std::move(res));
        }

        if (action == "set_picture")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            auto const* modeVal = FindParam(params, "mode");
            if (!targetStr || !modeVal)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "display.set_picture requires 'target' and 'mode'");
                return Value(nullptr);
            }
            int modeIndex = -1;
            if (modeVal->IsInt())
            {
                int64_t v = modeVal->AsInt64(-1);
                if (v >= 0 && v <= 2) modeIndex = static_cast<int>(v);
            }
            else if (modeVal->IsString())
            {
                std::string const s = ToLowerAscii(modeVal->AsString());
                if (s == "standard") modeIndex = 0;
                else if (s == "game") modeIndex = 1;
                else if (s == "movie") modeIndex = 2;
            }
            if (modeIndex < 0)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "mode must be 'standard', 'game', or 'movie'");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            auto outcome = m_host.SetDisplayPictureMode(resolved.targets.front(), modeIndex);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.set_picture failed"));
                return Value(nullptr);
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["picture_mode"] = Value(modeIndex);
            return Value(std::move(res));
        }

        if (action == "set_dimming")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            auto const* levelVal = FindParam(params, "level");
            if (!targetStr || !levelVal)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "display.set_dimming requires 'target' and 'level'");
                return Value(nullptr);
            }
            int level = -1;
            if (levelVal->IsInt())
            {
                int64_t v = levelVal->AsInt64(-1);
                if (v >= 0 && v <= 3) level = static_cast<int>(v);
            }
            else if (levelVal->IsString())
            {
                std::string const s = ToLowerAscii(levelVal->AsString());
                if (s == "off") level = 0;
                else if (s == "low") level = 1;
                else if (s == "medium") level = 2;
                else if (s == "high") level = 3;
            }
            if (level < 0)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "level must be 'off', 'low', 'medium', or 'high'");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            auto outcome = m_host.SetDisplayLocalDimming(resolved.targets.front(), level);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.set_dimming failed"));
                return Value(nullptr);
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["local_dimming"] = Value(level);
            return Value(std::move(res));
        }

        if (action == "set_contrast")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            auto valOpt = GetOptionalIntParam(params, "value");
            if (!targetStr || !valOpt.has_value() || *valOpt < 0 || *valOpt > 100)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display.set_contrast requires 'target' and integer 'value' in 0..100");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            auto outcome = m_host.SetDisplayContrast(resolved.targets.front(), static_cast<int>(*valOpt));
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.set_contrast failed"));
                return Value(nullptr);
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["contrast"] = Value(*valOpt);
            return Value(std::move(res));
        }

        if (action == "set_rotation")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            auto degOpt = GetOptionalIntParam(params, "degrees");
            if (!targetStr || !degOpt.has_value()
                || (*degOpt != 0 && *degOpt != 90 && *degOpt != 180 && *degOpt != 270))
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display.set_rotation requires 'target' and degrees in {0, 90, 180, 270}");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            auto outcome = m_host.SetDisplayRotation(resolved.targets.front(), static_cast<int>(*degOpt));
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.set_rotation failed"));
                return Value(nullptr);
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["rotation_degrees"] = Value(*degOpt);
            return Value(std::move(res));
        }

        if (action == "set_mode")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            if (!targetStr)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "display.set_mode requires 'target'");
                return Value(nullptr);
            }
            auto modeIdOpt = GetOptionalIntParam(params, "mode_id");
            auto widthOpt = GetOptionalIntParam(params, "width");
            auto heightOpt = GetOptionalIntParam(params, "height");
            auto hidpiOpt = GetOptionalBoolParam(params, "hidpi");
            if (!modeIdOpt.has_value() && (!widthOpt.has_value() || !heightOpt.has_value()))
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display.set_mode requires 'mode_id' or ('width' and 'height')");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            auto outcome = m_host.SetDisplayMode(
                resolved.targets.front(),
                modeIdOpt ? std::optional<uint32_t>(static_cast<uint32_t>(*modeIdOpt)) : std::nullopt,
                widthOpt ? std::optional<int>(static_cast<int>(*widthOpt)) : std::nullopt,
                heightOpt ? std::optional<int>(static_cast<int>(*heightOpt)) : std::nullopt,
                hidpiOpt);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.set_mode failed"));
                return Value(nullptr);
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["applied"] = Value(true);
            return Value(std::move(res));
        }

        if (action == "set_refresh_rate")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            auto hzOpt = GetOptionalIntParam(params, "hz");
            if (!targetStr || !hzOpt.has_value() || *hzOpt <= 0 || *hzOpt > 1000)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display.set_refresh_rate requires 'target' and positive 'hz'");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            auto outcome = m_host.SetDisplayRefreshRate(resolved.targets.front(), static_cast<int>(*hzOpt));
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.set_refresh_rate failed"));
                return Value(nullptr);
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["refresh_hz"] = Value(*hzOpt);
            return Value(std::move(res));
        }

        if (action == "identify")
        {
            std::vector<DisplayDescriptor> targets;
            std::vector<std::tuple<std::string, uint32_t, std::string>> explicitLabels;
            if (auto const* arrVal = FindParam(params, "targets"))
            {
                auto const* arr = arrVal->AsArray();
                if (!arr)
                {
                    outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "targets must be an array");
                    return Value(nullptr);
                }
                for (auto const& item : *arr)
                {
                    auto const* o = item.AsObject();
                    if (!o) continue;
                    std::string id = GetOptionalStringParam(*o, "id").value_or("");
                    uint32_t num = static_cast<uint32_t>(GetOptionalIntParam(*o, "number").value_or(1));
                    std::string name = GetOptionalStringParam(*o, "name").value_or("");
                    if (!id.empty()) explicitLabels.emplace_back(std::move(id), num, std::move(name));
                }
            }
            else if (auto targetStr = GetOptionalStringParam(params, "target"))
            {
                auto resolved = ResolveDisplaySelector(displays, *targetStr, /*allowAll=*/true, locked, selectedId);
                if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
                targets = std::move(resolved.targets);
            }
            else
            {
                targets = displays;
            }
            auto outcome = m_host.IdentifyDisplays(targets, explicitLabels);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrSessionOrPlatform, "NO_GUI_SESSION",
                    "Unable to display screen identification overlay"));
                return Value(nullptr);
            }
            Object res;
            res["identified"] = Value(true);
            return Value(std::move(res));
        }

        if (action == "rename")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            auto nameOpt = GetOptionalStringParam(params, "name");
            if (!targetStr || !nameOpt)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "display.rename requires 'target' and 'name'");
                return Value(nullptr);
            }
            std::string const trimmed = TrimUtf8(*nameOpt);
            size_t const cpLen = CountUtf8CodePoints(trimmed);
            if (cpLen < 1u || cpLen > 16u)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "Display name must be 1..16 characters");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            auto outcome = m_host.RenameDisplay(resolved.targets.front(), trimmed);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT", "display.rename failed"));
                return Value(nullptr);
            }
            Object ev;
            ev["display_id"] = Value(resolved.targets.front().id);
            ev["name"] = Value(trimmed);
            EmitEvent("display", "display.renamed", false, ev);
            return Value(std::move(ev));
        }

        if (action == "set_port_host")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            auto portOpt = GetOptionalIntParam(params, "port");
            auto hostOpt = GetOptionalStringParam(params, "host");
            if (!targetStr || !portOpt.has_value() || *portOpt <= 0 || !hostOpt
                || (*hostOpt != "mac" && *hostOpt != "win" && *hostOpt != "auto"))
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display.set_port_host requires 'target', positive integer 'port', and 'host' in {'mac','win','auto'}");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            auto outcome = m_host.SetDisplayPortHost(
                resolved.targets.front(),
                static_cast<uint32_t>(*portOpt),
                *hostOpt);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.set_port_host failed"));
                return Value(nullptr);
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["port"] = Value(*portOpt);
            res["host"] = Value(*hostOpt);
            return Value(std::move(res));
        }

        if (action == "swap_binding")
        {
            auto targetAStr = GetOptionalStringParam(params, "target_a");
            auto targetBStr = GetOptionalStringParam(params, "target_b");
            if (!targetAStr || !targetBStr)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display.swap_binding requires 'target_a' and 'target_b'");
                return Value(nullptr);
            }
            auto resA = ResolveDisplaySelector(displays, *targetAStr, false, locked, selectedId);
            if (!resA.Ok()) { outErr = *resA.error; return Value(nullptr); }
            auto resB = ResolveDisplaySelector(displays, *targetBStr, false, locked, selectedId);
            if (!resB.Ok()) { outErr = *resB.error; return Value(nullptr); }
            if (resA.targets.front().id == resB.targets.front().id)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "target_a and target_b must refer to different displays");
                return Value(nullptr);
            }
            auto outcome = m_host.SwapDisplayBindings(resA.targets.front(), resB.targets.front());
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT", "display.swap_binding failed"));
                return Value(nullptr);
            }
            EmitEvent("display", "display.topology_changed", true, Object{});
            Object res;
            res["swapped"] = Value(true);
            return Value(std::move(res));
        }

        if (action == "rebuild_topology")
        {
            std::optional<DisplayDescriptor> targetOpt;
            if (auto targetStr = GetOptionalStringParam(params, "target"))
            {
                auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
                if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
                targetOpt = resolved.targets.front();
            }
            bool const proxyViaPeer = GetOptionalBoolParam(params, "proxy_via_peer").value_or(false);
            auto outcome = m_host.RebuildDisplayTopology(targetOpt, proxyViaPeer);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED",
                    "display.rebuild_topology failed"));
                return Value(nullptr);
            }
            EmitEvent("display", "display.topology_changed", true, Object{});
            Object res;
            res["rebuilt"] = Value(true);
            return Value(std::move(res));
        }

        outErr = RpcError::Make(kErrMethodNotFound, "INVALID_PARAMS",
            "Unknown display method: display." + std::string(action));
        return Value(nullptr);
    }

    Value ControlRpcDispatcher::HandleStateSnapshot(
        Object const& params,
        std::optional<RpcError>& outErr)
    {
        std::unordered_set<std::string> requestedDomains;
        if (auto const* dVal = FindParam(params, "domains"))
        {
            auto const* arr = dVal->AsArray();
            if (!arr)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "domains must be an array of strings");
                return Value(nullptr);
            }
            for (auto const& item : *arr)
            {
                if (!item.IsString())
                {
                    outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "domains entries must be strings");
                    return Value(nullptr);
                }
                requestedDomains.insert(item.AsString());
            }
        }
        auto want = [&](std::string const& domain) {
            return requestedDomains.empty() || requestedDomains.contains(domain);
        };

        Object snap;
        snap["schema_version"] = Value(1);
        snap["revision"] = Value(m_snapshotRevision.load(std::memory_order_relaxed));
        if (want("daemon"))
        {
            snap["daemon"] = SerializeDaemonStatus(m_host.GetDaemonStatus());
        }
        if (want("config"))
        {
            snap["config"] = m_host.GetConfigRedacted(std::nullopt);
        }
        if (want("display") || want("displays"))
        {
            auto const displays = m_host.ListDisplays();
            Array arr;
            arr.reserve(displays.size());
            for (auto const& d : displays) arr.push_back(SerializeDisplay(d));
            Object dispSec;
            dispSec["selected_id"] = Value(m_host.SelectedDisplayId());
            dispSec["items"] = Value(std::move(arr));
            snap["displays"] = Value(std::move(dispSec));
        }
        return Value(std::move(snap));
    }

    Value ControlRpcDispatcher::HandleEventsMethod(
        std::string_view action,
        Object const& params,
        std::optional<RpcError>& outErr)
    {
        if (action == "subscribe")
        {
            Array subscribed;
            if (auto const* topicsVal = FindParam(params, "topics"))
            {
                auto const* arr = topicsVal->AsArray();
                if (!arr || arr->empty())
                {
                    outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                        "events.subscribe 'topics' must be a non-empty array");
                    return Value(nullptr);
                }
                for (auto const& item : *arr)
                {
                    if (!item.IsString() || !IsValidTopic(item.AsString()))
                    {
                        outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                            "Unknown event topic in events.subscribe");
                        return Value(nullptr);
                    }
                    subscribed.push_back(item);
                }
            }
            else
            {
                subscribed.push_back(Value("all"));
            }

            Object res;
            res["subscribed"] = Value(std::move(subscribed));
            if (GetOptionalBoolParam(params, "include_snapshot").value_or(false))
            {
                res["snapshot"] = HandleStateSnapshot(Object{}, outErr);
                if (outErr.has_value()) return Value(nullptr);
            }
            return Value(std::move(res));
        }
        if (action == "unsubscribe")
        {
            Object res;
            res["unsubscribed"] = Value(true);
            return Value(std::move(res));
        }

        outErr = RpcError::Make(kErrMethodNotFound, "INVALID_PARAMS",
            "Unknown events method: events." + std::string(action));
        return Value(nullptr);
    }
} // namespace MiDisplay::ControlRpc
