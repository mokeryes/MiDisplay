#include "ControlRpcDispatcher.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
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

        std::string EnsureHostIdPrefix(std::string_view raw)
        {
            std::string const trimmed = TrimUtf8(raw);
            if (trimmed.empty()) return {};
            if (trimmed.rfind("host:", 0) == 0) return trimmed;
            return "host:" + trimmed;
        }

        std::string FormatCoreAbiVersionString(uint32_t abi)
        {
            if (abi == 0u) return "1.0 (0x00010000)";
            uint32_t const major = (abi >> 16u) & 0xFFFFu;
            uint32_t const minor = abi & 0xFFFFu;
            char buf[40]{};
            std::snprintf(buf, sizeof(buf), "%u.%u (0x%08X)", major, minor, abi);
            return std::string(buf);
        }

        uint8_t HostIndexFromOs(std::string_view os) noexcept
        {
            std::string const lower = ToLowerAscii(os);
            if (lower == "macos" || lower == "mac" || lower == "darwin") return 1u;
            return 0u;
        }

        int32_t PeerHostIndexFromOs(std::string_view os) noexcept
        {
            std::string const lower = ToLowerAscii(os);
            if (lower == "macos" || lower == "mac" || lower == "darwin") return 1;
            if (lower == "windows" || lower == "win" || lower == "win32") return 0;
            return -1;
        }

        std::string NormalizePlatformString(std::string_view os)
        {
            std::string const lower = ToLowerAscii(os);
            if (lower == "macos" || lower == "mac" || lower == "darwin") return "macos";
            if (lower == "windows" || lower == "win" || lower == "win32") return "windows";
            return "unknown";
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

        bool IsValidUiSurface(std::string_view surface) noexcept
        {
            return surface == "panel"
                || surface == "center"
                || surface == "synergy"
                || surface == "audio"
                || surface == "preferences";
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

        // Exact 1:1 parity with `core-rs/crates/midisplay-control/src/protocol.rs::is_agent_readonly_method` (§3.3, §4.2).
        // Fail-closed: `clipboard.history` (sensitive S), `ui.launch`, and ALL mutating/visual/human-confirm
        // methods strictly return false (`-32003 AGENT_GATE_DENIED`).
        bool IsAgentReadOnlyAllowed(std::string_view method, Object const& params) noexcept
        {
            if (method == "rpc.hello"
                || method == "daemon.status"
                || method == "daemon.permissions"
                || method == "ui.status"
                || method == "events.subscribe"
                || method == "events.unsubscribe"
                || method == "state.snapshot"
                || method == "config.get"
                || method == "config.validate"
                || method == "config.export"
                || method == "display.list"
                || method == "display.get"
                || method == "layout.get"
                || method == "topology.get"
                || method == "peer.status"
                || method == "peer.scan"
                || method == "kvm.status"
                || method == "clipboard.status"
                || method == "transfer.list"
                || method == "audio.status"
                || method == "hotkey.list"
                || method == "diag.report"
                || method == "update.check"
                || method == "update.status"
                || method == "agent.status"
                || method == "agent.audit_verify")
            {
                return true;
            }
            if (method == "agent.audit_export")
            {
                auto it = params.find("output_path");
                if (it == params.end() || it->second.IsNull()) return true;
                if (!it->second.IsString()) return false;
                return TrimUtf8(it->second.AsString()).empty();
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
            if (!v || v->IsNull() || !v->IsString()) return std::nullopt;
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

        std::optional<double> GetOptionalDoubleParam(Object const& params, std::string const& key)
        {
            auto const* v = FindParam(params, key);
            if (!v || !v->IsNumber()) return std::nullopt;
            double const d = v->AsDouble();
            return std::isfinite(d) ? std::optional<double>(d) : std::nullopt;
        }

        std::optional<uint32_t> ParseUint32Token(std::string_view raw) noexcept
        {
            std::string const s = TrimUtf8(raw);
            if (s.empty()) return std::nullopt;
            if (auto parsed = DdcProtocol::Detail::ParseFlexibleU16Token(s))
            {
                return static_cast<uint32_t>(*parsed);
            }
            uint64_t acc = 0u;
            for (char ch : s)
            {
                if (ch < '0' || ch > '9') return std::nullopt;
                acc = acc * 10u + static_cast<uint64_t>(ch - '0');
                if (acc > 0xFFFFFFFFu) return std::nullopt;
            }
            return static_cast<uint32_t>(acc);
        }

        std::optional<uint32_t> GetOptionalUintOrStringIdParam(
            Object const& params,
            std::string const& key,
            std::string_view canonicalPrefix = {})
        {
            auto const* v = FindParam(params, key);
            if (!v || v->IsNull()) return std::nullopt;
            if (v->IsInt())
            {
                int64_t const n = v->AsInt64(-1);
                if (n < 0 || n > 0xFFFFFFFFLL) return std::nullopt;
                return static_cast<uint32_t>(n);
            }
            if (v->IsString())
            {
                std::string s = TrimUtf8(v->AsString());
                if (!canonicalPrefix.empty()
                    && s.size() > canonicalPrefix.size()
                    && s.compare(0, canonicalPrefix.size(), canonicalPrefix) == 0)
                {
                    s = s.substr(canonicalPrefix.size());
                }
                return ParseUint32Token(s);
            }
            return std::nullopt;
        }

        // Parses DDC port spec from `"0x60:17"` / `"96:17"` / `"17"` / `"0x11"` / `"dp"` / `"hdmi1"` / `"hdmi2"` / `"usbc"`
        // or explicit numeric `opcode` + `code`.
        std::optional<std::pair<uint32_t, uint32_t>> ParseDdcPortSpec(
            Object const& params,
            std::string const& stringKey,
            bool isSmart)
        {
            uint32_t opcode = 0x60u;
            if (auto opOpt = GetOptionalIntParam(params, "opcode"))
            {
                if (*opOpt <= 0 || *opOpt > 0xFF) return std::nullopt;
                opcode = static_cast<uint32_t>(*opOpt);
            }
            if (auto codeOpt = GetOptionalIntParam(params, "code"))
            {
                if (*codeOpt <= 0 || *codeOpt > 0xFFFF) return std::nullopt;
                return std::pair<uint32_t, uint32_t>{ opcode, static_cast<uint32_t>(*codeOpt) };
            }
            if (auto const* v = FindParam(params, stringKey); v && !v->IsNull())
            {
                if (v->IsInt())
                {
                    int64_t const c = v->AsInt64(-1);
                    if (c <= 0 || c > 0xFFFF) return std::nullopt;
                    return std::pair<uint32_t, uint32_t>{ opcode, static_cast<uint32_t>(c) };
                }
                if (v->IsString())
                {
                    std::string const raw = TrimUtf8(v->AsString());
                    if (size_t const colon = raw.find(':'); colon != std::string::npos)
                    {
                        auto opParsed = DdcProtocol::Detail::ParseFlexibleU16Token(raw.substr(0, colon));
                        auto codeParsed = DdcProtocol::Detail::ParseFlexibleU16Token(raw.substr(colon + 1u));
                        if (opParsed && codeParsed && *opParsed > 0u && *opParsed <= 0xFFu && *codeParsed > 0u)
                        {
                            return std::pair<uint32_t, uint32_t>{
                                static_cast<uint32_t>(*opParsed),
                                static_cast<uint32_t>(*codeParsed)
                            };
                        }
                        return std::nullopt;
                    }
                    if (auto parsed = ControlRpcDispatcher::ParseInputCode(*v, isSmart))
                    {
                        return std::pair<uint32_t, uint32_t>{ opcode, parsed->second };
                    }
                }
            }
            return std::nullopt;
        }

        // Allowed schema v1 config key prefix/exact validation for config.set / config.unset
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

        Value SerializeChoice(DisplayChoiceDescriptor const& c)
        {
            Object o;
            o["id"] = Value(c.id);
            o["label"] = Value(c.label);
            if (c.opcode.has_value()) o["opcode"] = Value(static_cast<int64_t>(*c.opcode));
            if (c.code.has_value()) o["code"] = Value(static_cast<int64_t>(*c.code));
            o["anchored_local"] = Value(c.anchoredLocal);
            return Value(std::move(o));
        }

        Value SerializeTransferItem(EngineHistory::TransferEntry const& entry)
        {
            Object o;
            o["id"] = Value(entry.canonicalId.empty()
                ? EngineHistory::FormatTransferEntryId(entry.slotId)
                : entry.canonicalId);
            o["title"] = Value(entry.title);
            std::string detail;
            if (!entry.failureReason.empty()) detail = entry.failureReason;
            else if (!entry.peerName.empty()) detail = entry.peerName;
            o["detail"] = Value(detail);
            o["kind"] = Value(entry.kind.empty() ? "file" : entry.kind);
            o["direction"] = Value(entry.isSending ? "send" : "receive");

            std::string stateStr = "pending";
            bool isFinished = false;
            switch (entry.phase)
            {
            case EngineHistory::TransferPhaseKind::Preparing: stateStr = "pending"; break;
            case EngineHistory::TransferPhaseKind::Active: stateStr = "active"; break;
            case EngineHistory::TransferPhaseKind::Paused: stateStr = "paused"; break;
            case EngineHistory::TransferPhaseKind::Completed: stateStr = "completed"; isFinished = true; break;
            case EngineHistory::TransferPhaseKind::Failed: stateStr = "failed"; isFinished = true; break;
            case EngineHistory::TransferPhaseKind::Cancelled: stateStr = "cancelled"; isFinished = true; break;
            }
            o["state"] = Value(stateStr);
            if (!isFinished)
            {
                o["progress_percent"] = Value(std::clamp(entry.percent, 0, 100));
            }
            o["bytes_transferred"] = Value(entry.bytesDone);
            o["total_bytes"] = Value(entry.totalBytes);
            o["speed_bps"] = Value(static_cast<uint64_t>(std::max(0.0, entry.bytesPerSec)));
            o["timestamp_ms"] = Value(entry.stampEpochSec * 1000u);
            if (!entry.firstPathUtf8.empty())
            {
                o["local_path"] = Value(entry.firstPathUtf8);
            }
            if (!entry.thumbnail.empty() && entry.thumbnail.size() <= EngineHistory::kMaxThumbnailBytes)
            {
                o["thumbnail_jpeg_b64"] = Value(entry.thumbnail);
            }
            Array actions;
            if (entry.phase == EngineHistory::TransferPhaseKind::Active)
            {
                actions.push_back(Value("pause"));
                actions.push_back(Value("cancel"));
            }
            else if (entry.phase == EngineHistory::TransferPhaseKind::Paused)
            {
                actions.push_back(Value("resume"));
                actions.push_back(Value("cancel"));
            }
            else if (isFinished)
            {
                if (entry.phase == EngineHistory::TransferPhaseKind::Completed
                    && (entry.canReveal || !entry.firstPathUtf8.empty() || !entry.destDirUtf8.empty()))
                {
                    actions.push_back(Value("reveal"));
                }
                actions.push_back(Value("dismiss"));
            }
            o["actions"] = Value(std::move(actions));
            return Value(std::move(o));
        }

        Value SerializeClipboardHistoryItem(EngineHistory::ClipboardEntry const& entry)
        {
            Object o;
            o["id"] = Value(entry.canonicalId.empty()
                ? EngineHistory::FormatClipboardEntryId(entry.id)
                : entry.canonicalId);
            o["title"] = Value(entry.textPreview);
            o["detail"] = Value(entry.peerName);
            o["kind"] = Value(entry.kind.empty() ? "text" : entry.kind);
            o["source_host"] = Value(entry.local ? "local" : (entry.peerName.empty() ? "remote" : entry.peerName));
            o["timestamp_ms"] = Value(entry.receivedEpochSec * 1000u);
            o["byte_size"] = Value(static_cast<uint64_t>(entry.textPreview.size()));
            if (!entry.thumbnail.empty() && entry.thumbnail.size() <= EngineHistory::kMaxThumbnailBytes)
            {
                o["thumbnail_jpeg_b64"] = Value(entry.thumbnail);
            }
            Array actions;
            if (!entry.previewOnly && (entry.isImage || entry.kind == "text"))
            {
                actions.push_back(Value("copy"));
            }
            o["actions"] = Value(std::move(actions));
            return Value(std::move(o));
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
        // Centralized fail-closed AgentGate allowlist across ALL 16 domains (Spec §§3.2, 3.3, 4.2).
        if ((ctx.channel == ChannelKind::Agent || ctx.effectiveActor == ActorKind::AiAgent)
            && !IsAgentReadOnlyAllowed(method, params))
        {
            outErr = RpcError::Make(
                kErrPermissionDenied,
                "AGENT_GATE_DENIED",
                "Method denied for AI Agent without active Interactive AgentGate authorization: " + std::string(method));
            return Value(nullptr);
        }

        if (method == "rpc.hello")
        {
            return HandleRpcHello(params, ctx, outErr);
        }
        if (method == "state.snapshot")
        {
            return HandleStateSnapshot(params, ctx, outErr);
        }

        size_t const dot = method.find('.');
        if (dot == std::string_view::npos || dot == 0u || dot + 1u >= method.size())
        {
            outErr = RpcError::Make(kErrMethodNotFound, "METHOD_NOT_FOUND",
                "Unknown JSON-RPC method: " + std::string(method));
            return Value(nullptr);
        }

        std::string_view const domain = method.substr(0, dot);
        std::string_view const action = method.substr(dot + 1u);

        if (domain == "daemon") return HandleDaemonMethod(action, params, ctx, outErr);
        if (domain == "ui") return HandleUiMethod(action, params, ctx, outErr);
        if (domain == "config") return HandleConfigMethod(action, params, ctx, outErr);
        if (domain == "display") return HandleDisplayMethod(action, params, ctx, outErr);
        if (domain == "layout") return HandleLayoutMethod(action, params, outErr);
        if (domain == "topology") return HandleTopologyMethod(action, params, outErr);
        if (domain == "peer") return HandlePeerMethod(action, params, outErr);
        if (domain == "kvm") return HandleKvmMethod(action, params, outErr);
        if (domain == "clipboard") return HandleClipboardMethod(action, params, outErr);
        if (domain == "transfer") return HandleTransferMethod(action, params, outErr);
        if (domain == "audio") return HandleAudioMethod(action, params, outErr);
        if (domain == "hotkey") return HandleHotkeyMethod(action, params, outErr);
        if (domain == "diag") return HandleDiagMethod(action, params, outErr);
        if (domain == "update") return HandleUpdateMethod(action, params, outErr);
        if (domain == "agent") return HandleAgentMethod(action, params, ctx, outErr);
        if (domain == "events") return HandleEventsMethod(action, params, ctx, outErr);

        outErr = RpcError::Make(kErrMethodNotFound, "METHOD_NOT_FOUND",
            "Unknown JSON-RPC method: " + std::string(method));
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
        res["host_id"] = Value(EnsureHostIdPrefix(st.hostId));
        res["platform"] = Value("windows");
        res["mode"] = Value(st.daemonMode ? "headless" : "desktop");
        res["channel"] = Value(ctx.channel == ChannelKind::Agent ? "agent" : "control");
        res["effective_actor"] = Value(ctx.effectiveActor == ActorKind::AiAgent ? "agent" : "human");
        Array caps;
        for (char const* c : {
            "ndjson", "events", "dual_channel", "config_v1", "ui_directives", "snapshot_v1",
            "daemon", "ui", "config", "display", "layout", "topology", "peer", "kvm",
            "clipboard", "transfer", "audio", "hotkey", "diag", "update", "agent"
        })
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
        out["host_id"] = Value(EnsureHostIdPrefix(s.hostId));
        out["platform"] = Value("windows");
        out["uptime_s"] = Value(static_cast<uint64_t>(std::max(0.0, s.uptimeSeconds)));
        out["mode"] = Value(s.daemonMode ? "headless" : "desktop");
        out["ui_connected"] = Value(s.uiConnected);
        out["config_path"] = Value(s.configPath);
        out["state_path"] = Value(s.statePath);
        out["ipc_path"] = Value(s.ipcPath);
        out["agent_ipc_path"] = Value(s.agentIpcPath);
        out["memory_rss_bytes"] = Value(s.memoryRssBytes);
        out["rust_core"] = Value(FormatCoreAbiVersionString(s.coreAbiVersion));
        return Value(std::move(out));
    }

    Value ControlRpcDispatcher::SerializeUiStatus(UiStatusInfo const& s)
    {
        Object out;
        out["connected"] = Value(s.connected);
        Array clientsArr;
        for (auto const& c : s.clients)
        {
            Object co;
            co["pid"] = Value(static_cast<int64_t>(c.pid));
            co["client_version"] = Value(c.clientVersion);
            Array ow;
            for (auto const& w : c.openWindows) ow.push_back(Value(w));
            co["open_windows"] = Value(std::move(ow));
            if (!c.activePage.empty()) co["active_page"] = Value(c.activePage);
            clientsArr.push_back(Value(std::move(co)));
        }
        if (clientsArr.empty() && s.connected && s.pid != 0u)
        {
            Object co;
            co["pid"] = Value(static_cast<int64_t>(s.pid));
            co["client_version"] = Value("");
            Array ow;
            for (auto const& w : s.openWindows) ow.push_back(Value(w));
            co["open_windows"] = Value(std::move(ow));
            if (!s.activePage.empty()) co["active_page"] = Value(s.activePage);
            clientsArr.push_back(Value(std::move(co)));
        }
        out["clients"] = Value(std::move(clientsArr));
        Array owArr;
        for (auto const& w : s.openWindows) owArr.push_back(Value(w));
        out["open_windows"] = Value(std::move(owArr));
        if (!s.activePage.empty()) out["active_page"] = Value(s.activePage);
        return Value(std::move(out));
    }

    Value ControlRpcDispatcher::SerializePermissionsSnapshot(PermissionsInfo const& p, AudioStatusInfo const& a)
    {
        Object out;
        out["accessibility"] = Value(p.inputServiceState == "installed");
        out["media_key_tap_active"] = Value(a.volumeHookRunning);
        out["bluetooth"] = Value(p.bluetoothReady ? "authorized" : "denied");
        out["bluetooth_authorized"] = Value(p.bluetoothReady);
        out["local_network"] = Value(p.firewallAllowed ? "authorized" : "not_determined");
        out["firewall_allowed"] = Value(p.firewallAllowed);
        Object isObj;
        isObj["state"] = Value(p.inputServiceState);
        if (p.inputServiceState == "installed")
        {
            isObj["detail"] = Value("MiDisplayInputService 已就绪");
            isObj["action"] = Value("");
        }
        else if (p.inputServiceState == "update_available")
        {
            isObj["detail"] = Value("MiDisplayInputService 有可用更新");
            isObj["action"] = Value("update");
        }
        else
        {
            isObj["detail"] = Value("未安装 UAC 跨屏输入服务");
            isObj["action"] = Value("install");
        }
        out["input_service"] = Value(std::move(isObj));
        out["launch_at_login"] = Value(p.launchAtLogin);
        out["launch_at_login_requires_approval"] = Value(false);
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
            auto const a = m_host.GetAudioStatus();
            return SerializePermissionsSnapshot(p, a);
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
            if (GetOptionalBoolParam(params, "dry_run").value_or(false))
            {
                Object res;
                res["dry_run"] = Value(true);
                res["stopping"] = Value(false);
                res["graceful"] = Value(graceful);
                res["restore_displays"] = Value(restoreDisplays);
                return Value(std::move(res));
            }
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
            if (GetOptionalBoolParam(params, "dry_run").value_or(false))
            {
                Object res;
                res["dry_run"] = Value(true);
                res["restarting"] = Value(false);
                return Value(std::move(res));
            }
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
            if (GetOptionalBoolParam(params, "dry_run").value_or(false))
            {
                Object res;
                res["dry_run"] = Value(true);
                res["kind"] = Value(*kind);
                return Value(std::move(res));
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

        outErr = RpcError::Make(kErrMethodNotFound, "METHOD_NOT_FOUND",
            "Unknown daemon method: daemon." + std::string(action));
        return Value(nullptr);
    }

    Value ControlRpcDispatcher::HandleUiMethod(
        std::string_view action,
        Object const& params,
        RequestContext const& /*ctx*/,
        std::optional<RpcError>& outErr)
    {
        if (action == "status")
        {
            return SerializeUiStatus(m_host.GetUiStatus());
        }

        auto surfaceOpt = GetOptionalStringParam(params, "surface");
        if (surfaceOpt.has_value() && !surfaceOpt->empty())
        {
            std::string const lower = ToLowerAscii(TrimUtf8(*surfaceOpt));
            if (!IsValidUiSurface(lower))
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "Invalid ui surface '" + lower + "' (expected panel|center|synergy|audio|preferences)");
                return Value(nullptr);
            }
            surfaceOpt = lower;
        }
        bool const launchUi = GetOptionalBoolParam(params, "launch_ui").value_or(false);
        bool const dryRun = GetOptionalBoolParam(params, "dry_run").value_or(false);

        if (action == "launch")
        {
            if (dryRun)
            {
                Object res;
                res["dry_run"] = Value(true);
                res["launched"] = Value(false);
                if (surfaceOpt.has_value()) res["surface"] = Value(*surfaceOpt);
                return Value(std::move(res));
            }
            auto outcome = m_host.LaunchUi(
                surfaceOpt ? std::optional<std::string_view>(*surfaceOpt) : std::nullopt);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(
                    kErrGuiNotConnected, "GUI_NOT_CONNECTED", "Failed to launch MiDisplayUI"));
                return Value(nullptr);
            }
            Object res = outcome.data.value_or(Object{});
            res["launched"] = Value(true);
            if (surfaceOpt.has_value()) res["surface"] = Value(*surfaceOpt);
            return Value(std::move(res));
        }

        if (dryRun && (action == "open" || action == "close" || action == "toggle"
                       || action == "quit" || action == "preview_hud" || action == "test_notice"))
        {
            auto const uiSt = m_host.GetUiStatus();
            if (!uiSt.connected && !launchUi && action != "close" && action != "quit")
            {
                outErr = RpcError::Make(kErrGuiNotConnected, "GUI_NOT_CONNECTED",
                    "MiDisplayUI is not connected; pass launch_ui=true to start it");
                return Value(nullptr);
            }
            Object res;
            res["dry_run"] = Value(true);
            res["action"] = Value("ui." + std::string(action));
            if (surfaceOpt.has_value()) res["surface"] = Value(*surfaceOpt);
            res["connected"] = Value(uiSt.connected);
            return Value(std::move(res));
        }

        if (action == "open")
        {
            std::string const surf = surfaceOpt.value_or("panel");
            auto outcome = m_host.OpenUiSurface(surf, launchUi);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrGuiNotConnected, "GUI_NOT_CONNECTED", "ui.open failed"));
                return Value(nullptr);
            }
            Object res = outcome.data.value_or(Object{});
            res["action"] = Value("ui.open");
            res["surface"] = Value(surf);
            return Value(std::move(res));
        }
        if (action == "close")
        {
            auto outcome = m_host.CloseUiSurface(
                surfaceOpt ? std::optional<std::string_view>(*surfaceOpt) : std::nullopt);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrGuiNotConnected, "GUI_NOT_CONNECTED", "ui.close failed"));
                return Value(nullptr);
            }
            Object res = outcome.data.value_or(Object{});
            res["action"] = Value("ui.close");
            if (surfaceOpt.has_value()) res["surface"] = Value(*surfaceOpt);
            return Value(std::move(res));
        }
        if (action == "toggle")
        {
            std::string const surf = surfaceOpt.value_or("panel");
            auto outcome = m_host.ToggleUiSurface(surf, launchUi);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrGuiNotConnected, "GUI_NOT_CONNECTED", "ui.toggle failed"));
                return Value(nullptr);
            }
            Object res = outcome.data.value_or(Object{});
            res["action"] = Value("ui.toggle");
            res["surface"] = Value(surf);
            return Value(std::move(res));
        }
        if (action == "quit")
        {
            auto outcome = m_host.QuitUi();
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "ui.quit failed"));
                return Value(nullptr);
            }
            Object res = outcome.data.value_or(Object{});
            res["action"] = Value("ui.quit");
            return Value(std::move(res));
        }
        if (action == "preview_hud")
        {
            auto outcome = m_host.PreviewHud(launchUi);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrGuiNotConnected, "GUI_NOT_CONNECTED", "ui.preview_hud failed"));
                return Value(nullptr);
            }
            Object res = outcome.data.value_or(Object{});
            res["action"] = Value("ui.preview_hud");
            return Value(std::move(res));
        }
        if (action == "test_notice")
        {
            auto title = GetOptionalStringParam(params, "title");
            auto detail = GetOptionalStringParam(params, "detail");
            auto outcome = m_host.TestNotice(
                launchUi,
                title ? std::optional<std::string_view>(*title) : std::nullopt,
                detail ? std::optional<std::string_view>(*detail) : std::nullopt);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrGuiNotConnected, "GUI_NOT_CONNECTED", "ui.test_notice failed"));
                return Value(nullptr);
            }
            Object res = outcome.data.value_or(Object{});
            res["action"] = Value("ui.test_notice");
            return Value(std::move(res));
        }

        outErr = RpcError::Make(kErrMethodNotFound, "METHOD_NOT_FOUND",
            "Unknown ui method: ui." + std::string(action));
        return Value(nullptr);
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
            bool const dryRun = GetOptionalBoolParam(params, "dry_run").value_or(false);
            if (!dryRun)
            {
                auto outcome = m_host.UnsetConfigKeys(keys);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "config.unset failed"));
                    return Value(nullptr);
                }
            }
            Array unsetArr;
            for (auto const& k : keys) unsetArr.push_back(Value(k));
            if (!dryRun)
            {
                Object ev;
                ev["source"] = Value("rpc");
                ev["keys"] = Value(unsetArr);
                EmitEvent("config", "config.reloaded", false, std::move(ev));
            }
            Object res;
            res["unset"] = Value(std::move(unsetArr));
            res["dry_run"] = Value(dryRun);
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

        outErr = RpcError::Make(kErrMethodNotFound, "METHOD_NOT_FOUND",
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

        std::string kind = "external";
        if (d.isOfflineProfile) kind = "offline";
        else if (d.builtin) kind = "builtin";
        else if (d.isSmart) kind = "smart";
        out["kind"] = Value(kind);

        out["is_builtin"] = Value(d.builtin);
        out["is_physical"] = Value(!d.isOfflineProfile);
        out["is_main"] = Value(d.isMain);
        out["is_smart"] = Value(d.isSmart);
        out["is_ddc"] = Value(d.isDdc);
        out["is_online"] = Value(d.online);
        out["is_connected"] = Value(d.isConnected || (d.isSmart && d.online));
        out["is_off"] = Value(!d.poweredOn);
        out["can_turn_off"] = Value(d.canSoftDisconnect || d.isSmart || d.isDdc || d.builtin);
        out["is_selected"] = Value(d.isSelected);
        out["is_cursor"] = Value(d.isCursorScreen);
        out["width"] = Value(std::max(0, d.widthPx));
        out["height"] = Value(std::max(0, d.heightPx));
        out["refresh_rate_hz"] = Value(std::max(0, d.refreshHz));
        out["mm_w"] = Value(std::max(0, d.mmW));
        out["mm_h"] = Value(std::max(0, d.mmH));
        out["channel"] = Value(d.channel);

        if (!d.ddcBlindWrite)
        {
            out["brightness"] = Value(std::clamp(d.brightness, 0, 100));
        }
        if (d.supportsContrast)
        {
            out["contrast"] = Value(std::clamp(d.contrast, 0, 100));
        }
        if (d.activeSource.has_value() && *d.activeSource > 0)
        {
            out["active_input_code"] = Value(static_cast<int64_t>(*d.activeSource));
        }
        out["supports_input_switch"] = Value(d.supportsInput || !d.ports.empty());
        out["rotation_degrees"] = Value(std::max(0, d.rotationDegrees));
        out["can_rotate"] = Value(!d.isOfflineProfile);
        out["status_text"] = Value(d.statusSummary);
        out["phase_text"] = Value(d.phaseText);

        if (d.pictureMode == 0) out["picture_mode"] = Value("standard");
        else if (d.pictureMode == 1) out["picture_mode"] = Value("game");
        else if (d.pictureMode == 2) out["picture_mode"] = Value("movie");

        out["hdr"] = Value(d.isHdr);

        if (d.localDimming == 0) out["dimming_level"] = Value("off");
        else if (d.localDimming == 1) out["dimming_level"] = Value("low");
        else if (d.localDimming == 2) out["dimming_level"] = Value("medium");
        else if (d.localDimming == 3) out["dimming_level"] = Value("high");

        out["probing"] = Value(d.ddcProbing);
        out["sync_input"] = Value(false);
        out["multi_display_sync_available"] = Value(false);
        out["can_swap"] = Value(d.isSmart);
        out["can_rebuild"] = Value(!d.isOfflineProfile && !d.builtin);

        Array portsArr;
        for (auto const& p : d.ports)
        {
            Object po;
            po["code"] = Value(static_cast<int64_t>(p.code));
            po["opcode"] = Value(static_cast<int64_t>(p.opcode & 0xFFu));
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
            mo["id"] = Value(std::to_string(m.modeId));
            mo["width"] = Value(std::max(0, m.width));
            mo["height"] = Value(std::max(0, m.height));
            mo["pixel_width"] = Value(std::max(0, m.width));
            mo["pixel_height"] = Value(std::max(0, m.height));
            mo["hidpi"] = Value(m.hidpi);
            Array rates;
            if (m.hz > 0) rates.push_back(Value(m.hz));
            mo["rates_hz"] = Value(std::move(rates));
            mo["active"] = Value(m.current);
            modesArr.push_back(Value(std::move(mo)));
        }
        out["modes"] = Value(std::move(modesArr));

        if (d.isDdc || d.forceAlphaOverlay || d.forceSoftwareGamma || d.manualDiagonalInches.has_value()
            || !d.ddcCustomPorts.empty() || !d.ddcLearnCandidates.empty())
        {
            Object ddc;
            std::string backend = "auto";
            std::string backendLabel = "DDC/CI";
            if (d.forceAlphaOverlay) { backend = "alpha"; backendLabel = "Alpha Overlay"; }
            else if (d.forceSoftwareGamma) { backend = "gamma"; backendLabel = "Gamma"; }
            ddc["backend"] = Value(backend);
            ddc["backend_label"] = Value(backendLabel);
            ddc["capabilities"] = Value(d.ddcCapabilities);
            if (d.manualDiagonalInches.has_value())
            {
                ddc["manual_diagonal_inches"] = Value(*d.manualDiagonalInches);
            }
            ddc["gamma_forced"] = Value(d.forceSoftwareGamma);
            ddc["alpha_forced"] = Value(d.forceAlphaOverlay);
            ddc["peer_pull_available"] = Value(d.canRelayPullBack);
            Array customPorts;
            for (auto const& cp : d.ddcCustomPorts) customPorts.push_back(SerializeChoice(cp));
            ddc["custom_ports"] = Value(std::move(customPorts));
            Array learnCands;
            for (auto const& lc : d.ddcLearnCandidates) learnCands.push_back(SerializeChoice(lc));
            ddc["learn_candidates"] = Value(std::move(learnCands));
            ddc["feedback"] = Value(d.ddcFeedback);
            out["ddc"] = Value(std::move(ddc));
        }

        if (d.isSmart || !d.smartId.empty() || d.adbEnabled || d.bleEnabled)
        {
            // SECURITY (§4.3): NEVER emit plaintext BLE token — only ble_paired/has_ble_token booleans!
            Object sm;
            sm["adb_enabled"] = Value(d.adbEnabled);
            sm["adb_address"] = Value(d.adbAddress);
            sm["adb_scanning"] = Value(d.adbScanning);
            sm["adb_available"] = Value(d.adbAvailable);
            Array discAddrs;
            for (auto const& a : d.discoveredAdbAddresses) discAddrs.push_back(SerializeChoice(a));
            sm["discovered_addresses"] = Value(std::move(discAddrs));
            sm["ble_enabled"] = Value(d.bleEnabled);
            sm["ble_paired"] = Value(d.hasBleToken && !d.bleDeviceId.empty());
            sm["has_ble_token"] = Value(d.hasBleToken);
            sm["ble_device_id"] = Value(d.bleDeviceId);
            sm["ble_searching"] = Value(d.bleSearching);
            sm["ble_repair_available"] = Value(d.canRepairBleViaAdb);
            Array discBle;
            for (auto const& b : d.discoveredBleDevices) discBle.push_back(SerializeChoice(b));
            sm["discovered_ble_devices"] = Value(std::move(discBle));
            sm["busy"] = Value(d.bleRepairing);
            sm["feedback"] = Value(d.smartFeedback);
            out["smart"] = Value(std::move(sm));
        }

        return Value(std::move(out));
    }

    Value ControlRpcDispatcher::SerializeHardwareHandoff(DisplayHandoffStateInfo const& h)
    {
        Object out;
        Array panels;
        for (auto const& p : h.panels)
        {
            Object po;
            po["id"] = Value(p.displayKey.empty() ? ("smart:" + std::to_string(p.key)) : p.displayKey);
            po["name"] = Value(p.name);
            po["input_code"] = Value(static_cast<int64_t>(p.source));
            po["online"] = Value(p.online);
            Array portsArr;
            for (uint32_t code : p.inputs) portsArr.push_back(Value(static_cast<int64_t>(code)));
            po["ports"] = Value(portsArr);
            Array rebuildArr;
            if (p.localSource != 0u) rebuildArr.push_back(Value(static_cast<int64_t>(p.localSource)));
            po["rebuild_ports"] = Value(std::move(rebuildArr));
            panels.push_back(Value(std::move(po)));
        }
        out["panels"] = Value(std::move(panels));
        out["busy"] = Value(h.busy);
        if (h.cancelId != 0u) out["cancel_id"] = Value(std::to_string(h.cancelId));
        out["status"] = Value(h.status);
        out["rebuild_supported"] = Value(!h.panels.empty());
        out["rebuild_hint"] = Value("");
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
        bool const dryRun = GetOptionalBoolParam(params, "dry_run").value_or(false);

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
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            return SerializeDisplay(resolved.targets.front());
        }

        if (action == "refresh")
        {
            std::optional<std::string> resolvedId;
            if (auto targetStr = GetOptionalStringParam(params, "target"))
            {
                auto resolved = ResolveDisplaySelector(displays, *targetStr, /*allowAll=*/true, locked, selectedId);
                if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
                if (resolved.targets.size() == 1u) resolvedId = resolved.targets.front().id;
            }
            if (!dryRun)
            {
                auto outcome = m_host.RefreshDisplays(
                    resolvedId ? std::optional<std::string_view>(*resolvedId) : std::nullopt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.refresh failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["refreshed"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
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
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            auto const& target = resolved.targets.front();
            if (!dryRun)
            {
                auto outcome = m_host.SelectDisplay(target);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.select failed"));
                    return Value(nullptr);
                }
                Object ev;
                ev["display_id"] = Value(target.id);
                EmitEvent("display", "display.selected_changed", false, std::move(ev));
            }
            Object res;
            res["selected_id"] = Value(target.id);
            res["dry_run"] = Value(dryRun);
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
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }

            Array applied;
            for (auto const& t : resolved.targets)
            {
                int const next = valOpt.has_value()
                    ? static_cast<int>(*valOpt)
                    : std::clamp<int>(t.brightness + static_cast<int>(*deltaOpt), 0, 100);
                if (!dryRun)
                {
                    auto outcome = m_host.SetDisplayBrightness(t, next);
                    if (!outcome.ok)
                    {
                        outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED",
                            "Failed to set brightness on " + t.id));
                        return Value(nullptr);
                    }
                }
                Object item;
                item["display_id"] = Value(t.id);
                item["brightness"] = Value(next);
                applied.push_back(Value(item));
                if (!dryRun)
                {
                    item["source"] = Value(ctx.effectiveActor == ActorKind::AiAgent ? "agent" : "rpc");
                    EmitEvent("display", "display.brightness_changed", false, std::move(item));
                }
            }
            Object res;
            res["applied"] = Value(std::move(applied));
            res["dry_run"] = Value(dryRun);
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
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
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
            if (!dryRun)
            {
                auto outcome = m_host.SetDisplayPower(target, *onOpt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED",
                        "display.set_power failed"));
                    return Value(nullptr);
                }
            }
            Object ev;
            ev["display_id"] = Value(target.id);
            ev["powered_on"] = Value(*onOpt);
            if (!dryRun) EmitEvent("display", "display.power_changed", false, ev);
            ev["dry_run"] = Value(dryRun);
            return Value(std::move(ev));
        }

        if (action == "wake_all")
        {
            if (!dryRun)
            {
                auto outcome = m_host.WakeAllDisplays();
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.wake_all failed"));
                    return Value(nullptr);
                }
                EmitEvent("display", "display.woke_all", false, Object{});
            }
            Object res;
            res["woken"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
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
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            Array applied;
            for (auto const& t : resolved.targets)
            {
                auto parsedInput = ParseInputCode(*inputVal, t.isSmart);
                if (!parsedInput)
                {
                    outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid input source value");
                    return Value(nullptr);
                }
                if (!dryRun)
                {
                    auto outcome = m_host.SetDisplayInput(t, parsedInput->first, parsedInput->second, syncAll);
                    if (!outcome.ok)
                    {
                        outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED",
                            "display.set_input failed on " + t.id));
                        return Value(nullptr);
                    }
                }
                Object item;
                item["display_id"] = Value(t.id);
                item["opcode"] = Value(static_cast<int64_t>(parsedInput->first));
                item["code"] = Value(static_cast<int64_t>(parsedInput->second));
                applied.push_back(Value(item));
                if (!dryRun) EmitEvent("display", "display.input_changed", false, std::move(item));
            }
            Object res;
            res["applied"] = Value(std::move(applied));
            res["dry_run"] = Value(dryRun);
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
            if (!dryRun)
            {
                auto outcome = m_host.SetDisplayPictureMode(resolved.targets.front(), modeIndex);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.set_picture failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["picture_mode"] = Value(modeIndex);
            res["dry_run"] = Value(dryRun);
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
            if (!dryRun)
            {
                auto outcome = m_host.SetDisplayLocalDimming(resolved.targets.front(), level);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.set_dimming failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["local_dimming"] = Value(level);
            res["dry_run"] = Value(dryRun);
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
            if (!dryRun)
            {
                auto outcome = m_host.SetDisplayContrast(resolved.targets.front(), static_cast<int>(*valOpt));
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.set_contrast failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["contrast"] = Value(*valOpt);
            res["dry_run"] = Value(dryRun);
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
            if (!dryRun)
            {
                auto outcome = m_host.SetDisplayRotation(resolved.targets.front(), static_cast<int>(*degOpt));
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.set_rotation failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["rotation_degrees"] = Value(*degOpt);
            res["dry_run"] = Value(dryRun);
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
            auto modeIdOpt = GetOptionalUintOrStringIdParam(params, "mode_id");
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
            if (!dryRun)
            {
                auto outcome = m_host.SetDisplayMode(
                    resolved.targets.front(),
                    modeIdOpt,
                    widthOpt ? std::optional<int>(static_cast<int>(*widthOpt)) : std::nullopt,
                    heightOpt ? std::optional<int>(static_cast<int>(*heightOpt)) : std::nullopt,
                    hidpiOpt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.set_mode failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["applied"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        if (action == "set_refresh_rate")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            auto hzNumOpt = GetOptionalDoubleParam(params, "hz");
            int const hzInt = hzNumOpt.has_value() ? static_cast<int>(std::llround(*hzNumOpt)) : 0;
            if (!targetStr || !hzNumOpt.has_value() || hzInt <= 0 || hzInt > 1000)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display.set_refresh_rate requires 'target' and positive 'hz'");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            if (!dryRun)
            {
                auto outcome = m_host.SetDisplayRefreshRate(resolved.targets.front(), hzInt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.set_refresh_rate failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["refresh_hz"] = Value(hzInt);
            res["dry_run"] = Value(dryRun);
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
            if (!dryRun)
            {
                auto outcome = m_host.IdentifyDisplays(targets, explicitLabels);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrSessionOrPlatform, "NO_GUI_SESSION",
                        "Unable to display screen identification overlay"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["identified"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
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
            DisplayDescriptor renameTarget{};
            std::string const trimmedTarget = TrimUtf8(*targetStr);
            if (trimmedTarget.rfind("topo:", 0) == 0)
            {
                auto const topo = m_host.GetTopologyState();
                bool found = false;
                for (auto const& m : topo.monitors)
                {
                    if (m.id == trimmedTarget)
                    {
                        if (!m.localDisplayId.empty())
                        {
                            auto resolvedLocal = ResolveDisplaySelector(displays, m.localDisplayId, false, locked, selectedId);
                            if (resolvedLocal.Ok())
                            {
                                renameTarget = resolvedLocal.targets.front();
                                found = true;
                                break;
                            }
                        }
                        renameTarget.id = m.id;
                        renameTarget.rawStableKey = m.rawMonitorKey.empty() ? m.id : m.rawMonitorKey;
                        renameTarget.name = m.name;
                        renameTarget.builtin = m.builtin;
                        found = true;
                        break;
                    }
                }
                if (!found)
                {
                    outErr = RpcError::Make(kErrTargetResolution, "NOT_FOUND",
                        "Topology monitor not found: " + trimmedTarget);
                    return Value(nullptr);
                }
            }
            else
            {
                auto resolved = ResolveDisplaySelector(displays, trimmedTarget, false, locked, selectedId);
                if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
                renameTarget = resolved.targets.front();
            }
            if (!dryRun)
            {
                auto outcome = m_host.RenameDisplay(renameTarget, trimmed);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT", "display.rename failed"));
                    return Value(nullptr);
                }
            }
            Object ev;
            ev["display_id"] = Value(renameTarget.id);
            ev["name"] = Value(trimmed);
            if (!dryRun) EmitEvent("display", "display.renamed", false, ev);
            ev["dry_run"] = Value(dryRun);
            return Value(std::move(ev));
        }

        if (action == "set_port_host")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            auto hostOpt = GetOptionalStringParam(params, "host");
            if (!targetStr || !hostOpt || (*hostOpt != "mac" && *hostOpt != "win" && *hostOpt != "auto"))
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display.set_port_host requires 'target', 'port', and 'host' in {'mac','win','auto'}");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            auto portParsed = ParseDdcPortSpec(params, "port", resolved.targets.front().isSmart);
            if (!portParsed || portParsed->second == 0u)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display.set_port_host requires valid 'port' code or port name");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.SetDisplayPortHost(resolved.targets.front(), portParsed->second, *hostOpt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.set_port_host failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["port"] = Value(static_cast<int64_t>(portParsed->second));
            res["host"] = Value(*hostOpt);
            res["dry_run"] = Value(dryRun);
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
            if (!dryRun)
            {
                auto outcome = m_host.SwapDisplayBindings(resA.targets.front(), resB.targets.front());
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT", "display.swap_binding failed"));
                    return Value(nullptr);
                }
                EmitEvent("display", "display.topology_changed", true, Object{});
            }
            Object res;
            res["swapped"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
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
            if (!dryRun)
            {
                auto outcome = m_host.RebuildDisplayTopology(targetOpt, proxyViaPeer);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED",
                        "display.rebuild_topology failed"));
                    return Value(nullptr);
                }
                EmitEvent("display", "display.topology_changed", true, Object{});
            }
            Object res;
            res["rebuilt"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        // --- Phase 2 extended display.* DDC / ADB / BLE / Handoff / Forget tools ---
        if (action == "handoff_cancel")
        {
            auto cancelId = GetOptionalUintOrStringIdParam(params, "cancel_id");
            if (!dryRun)
            {
                auto outcome = m_host.CancelDisplayHandoff(cancelId);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT", "display.handoff_cancel failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["cancelled"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        if (action == "probe_ddc")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            if (!targetStr)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "display.probe_ddc requires 'target'");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            if (!dryRun)
            {
                auto outcome = m_host.ProbeDisplayDdc(resolved.targets.front());
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.probe_ddc failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["probing"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        if (action == "set_backend")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            auto backendOpt = GetOptionalStringParam(params, "backend");
            if (!targetStr || !backendOpt)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display.set_backend requires 'target' and 'backend' (auto|gamma|alpha)");
                return Value(nullptr);
            }
            std::string const backend = ToLowerAscii(TrimUtf8(*backendOpt));
            if (backend != "auto" && backend != "gamma" && backend != "alpha")
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "backend must be 'auto', 'gamma', or 'alpha'");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            if (!dryRun)
            {
                auto outcome = m_host.SetDisplayBackend(resolved.targets.front(), backend);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.set_backend failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["backend"] = Value(backend);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        if (action == "set_inches")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            if (!targetStr)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "display.set_inches requires 'target'");
                return Value(nullptr);
            }
            std::optional<double> inchesOpt;
            if (auto const* v = FindParam(params, "inches"); v && !v->IsNull())
            {
                if (!v->IsNumber())
                {
                    outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "inches must be null or a number in 5.0..200.0");
                    return Value(nullptr);
                }
                double const d = v->AsDouble();
                if (!std::isfinite(d) || d < 5.0 || d > 200.0)
                {
                    outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "inches must be in 5.0..200.0");
                    return Value(nullptr);
                }
                inchesOpt = d;
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            if (!dryRun)
            {
                auto outcome = m_host.SetDisplayInches(resolved.targets.front(), inchesOpt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.set_inches failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["inches"] = inchesOpt.has_value() ? Value(*inchesOpt) : Value(nullptr);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        if (action == "ddc_port_add" || action == "ddc_port_edit" || action == "ddc_save_port")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            if (!targetStr)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "display." + std::string(action) + " requires 'target'");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            std::string const strKey = (action == "ddc_save_port") ? "candidate" : "port";
            auto parsed = ParseDdcPortSpec(params, strKey, resolved.targets.front().isSmart);
            if (!parsed)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display." + std::string(action) + " requires valid port/candidate opcode and code");
                return Value(nullptr);
            }
            std::string const label = TrimUtf8(GetOptionalStringParam(params, "label").value_or(""));
            if ((action == "ddc_port_add" || action == "ddc_port_edit") && label.empty())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "port label cannot be empty");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                ActionOutcome outcome = (action == "ddc_port_add")
                    ? m_host.AddDisplayDdcPort(resolved.targets.front(), parsed->first, parsed->second, label)
                    : (action == "ddc_port_edit")
                        ? m_host.EditDisplayDdcPort(resolved.targets.front(), parsed->first, parsed->second, label)
                        : m_host.SaveDisplayDdcPort(resolved.targets.front(), parsed->first, parsed->second, label);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED",
                        "display." + std::string(action) + " failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["opcode"] = Value(static_cast<int64_t>(parsed->first));
            res["code"] = Value(static_cast<int64_t>(parsed->second));
            if (!label.empty()) res["label"] = Value(label);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        if (action == "ddc_port_remove" || action == "ddc_learn")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            if (!targetStr)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "display." + std::string(action) + " requires 'target'");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            std::string const strKey = (action == "ddc_learn") ? "candidate" : "port";
            auto parsed = ParseDdcPortSpec(params, strKey, resolved.targets.front().isSmart);
            if (!parsed)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display." + std::string(action) + " requires valid port/candidate opcode and code");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                ActionOutcome outcome = (action == "ddc_port_remove")
                    ? m_host.RemoveDisplayDdcPort(resolved.targets.front(), parsed->first, parsed->second)
                    : m_host.LearnDisplayDdcPort(resolved.targets.front(), parsed->first, parsed->second);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED",
                        "display." + std::string(action) + " failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["opcode"] = Value(static_cast<int64_t>(parsed->first));
            res["code"] = Value(static_cast<int64_t>(parsed->second));
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        if (action == "ddc_port_reset" || action == "ddc_pull")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            if (!targetStr)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "display." + std::string(action) + " requires 'target'");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            if (!dryRun)
            {
                ActionOutcome outcome = (action == "ddc_port_reset")
                    ? m_host.ResetDisplayDdcPorts(resolved.targets.front())
                    : m_host.PullDisplayDdc(resolved.targets.front());
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED",
                        "display." + std::string(action) + " failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["ok"] = Value(true);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        if (action == "smart_scan")
        {
            if (!dryRun)
            {
                auto outcome = m_host.StartSmartMonitorScan();
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.smart_scan failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["scanning"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        if (action == "adb_set_address" || action == "adb_bind")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            auto addrOpt = GetOptionalStringParam(params, "address");
            if (!targetStr || !addrOpt || TrimUtf8(*addrOpt).empty())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display." + std::string(action) + " requires 'target' and non-empty 'address'");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            if (!dryRun)
            {
                ActionOutcome outcome = (action == "adb_set_address")
                    ? m_host.SetSmartMonitorAdbAddress(resolved.targets.front(), TrimUtf8(*addrOpt))
                    : m_host.BindSmartMonitorAdb(resolved.targets.front(), TrimUtf8(*addrOpt));
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED",
                        "display." + std::string(action) + " failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["address"] = Value(TrimUtf8(*addrOpt));
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        if (action == "adb_set_enabled" || action == "ble_set_enabled")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            auto enabledOpt = GetOptionalBoolParam(params, "enabled");
            if (!targetStr || !enabledOpt.has_value())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display." + std::string(action) + " requires 'target' and boolean 'enabled'");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            if (!dryRun)
            {
                ActionOutcome outcome = (action == "adb_set_enabled")
                    ? m_host.SetSmartMonitorAdbEnabled(resolved.targets.front(), *enabledOpt)
                    : m_host.SetSmartMonitorBleEnabled(resolved.targets.front(), *enabledOpt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED",
                        "display." + std::string(action) + " failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["enabled"] = Value(*enabledOpt);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        if (action == "adb_test" || action == "adb_unbind" || action == "ble_deploy"
            || action == "ble_repair" || action == "smart_forget")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            if (!targetStr)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "display." + std::string(action) + " requires 'target'");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }
            if (!dryRun)
            {
                ActionOutcome outcome;
                if (action == "adb_test") outcome = m_host.TestSmartMonitorAdb(resolved.targets.front());
                else if (action == "adb_unbind") outcome = m_host.UnbindSmartMonitorAdb(resolved.targets.front());
                else if (action == "ble_deploy") outcome = m_host.DeploySmartMonitorBle(resolved.targets.front());
                else if (action == "ble_repair") outcome = m_host.RepairSmartMonitorBle(resolved.targets.front());
                else outcome = m_host.ForgetSmartMonitor(resolved.targets.front());
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED",
                        "display." + std::string(action) + " failed"));
                    return Value(nullptr);
                }
                if (action == "smart_forget") EmitEvent("display", "display.topology_changed", true, Object{});
            }
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["ok"] = Value(true);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        if (action == "adb_move")
        {
            auto fromStr = GetOptionalStringParam(params, "from_target");
            auto toStr = GetOptionalStringParam(params, "to_target");
            if (!fromStr || !toStr)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display.adb_move requires 'from_target' and 'to_target'");
                return Value(nullptr);
            }
            auto resFrom = ResolveDisplaySelector(displays, *fromStr, false, locked, selectedId);
            if (!resFrom.Ok()) { outErr = *resFrom.error; return Value(nullptr); }
            auto resTo = ResolveDisplaySelector(displays, *toStr, false, locked, selectedId);
            if (!resTo.Ok()) { outErr = *resTo.error; return Value(nullptr); }
            if (!dryRun)
            {
                auto outcome = m_host.MoveSmartMonitorAdb(resFrom.targets.front(), resTo.targets.front());
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT", "display.adb_move failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["from_id"] = Value(resFrom.targets.front().id);
            res["to_id"] = Value(resTo.targets.front().id);
            res["moved"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        if (action == "adb_restart")
        {
            if (!dryRun)
            {
                auto outcome = m_host.RestartAdbServer();
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.adb_restart failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["restarted"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        if (action == "ble_discover" || action == "ble_stop_discover")
        {
            if (!dryRun)
            {
                ActionOutcome outcome = (action == "ble_discover")
                    ? m_host.StartBleDiscovery()
                    : m_host.StopBleDiscovery();
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED",
                        "display." + std::string(action) + " failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["discovering"] = Value(action == "ble_discover" && !dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        if (action == "ble_pair")
        {
            auto targetStr = GetOptionalStringParam(params, "target");
            auto deviceIdOpt = GetOptionalStringParam(params, "device_id");
            if (!targetStr || !deviceIdOpt || TrimUtf8(*deviceIdOpt).empty())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display.ble_pair requires 'target' and 'device_id'");
                return Value(nullptr);
            }
            auto resolved = ResolveDisplaySelector(displays, *targetStr, false, locked, selectedId);
            if (!resolved.Ok()) { outErr = *resolved.error; return Value(nullptr); }

            std::string const peripheralId = TrimUtf8(GetOptionalStringParam(params, "peripheral_id").value_or(""));
            if (dryRun)
            {
                bool const hasTok = GetOptionalBoolParam(params, "has_token").value_or(false)
                    || GetOptionalStringParam(params, "token_secret").has_value();
                Object res;
                res["display_id"] = Value(resolved.targets.front().id);
                res["device_id"] = Value(TrimUtf8(*deviceIdOpt));
                res["has_token"] = Value(hasTok);
                res["dry_run"] = Value(true);
                return Value(std::move(res));
            }
            auto tokenOpt = GetOptionalStringParam(params, "token_secret");
            if (!tokenOpt || TrimUtf8(*tokenOpt).empty())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "display.ble_pair requires 'token_secret' (passed via --token-stdin or --token-file)");
                return Value(nullptr);
            }
            auto outcome = m_host.PairSmartMonitorBle(
                resolved.targets.front(),
                TrimUtf8(*deviceIdOpt),
                peripheralId,
                *tokenOpt);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "display.ble_pair failed"));
                return Value(nullptr);
            }
            // SECURITY (§4.3): NEVER echo token_secret in RPC result or events!
            Object res;
            res["display_id"] = Value(resolved.targets.front().id);
            res["device_id"] = Value(TrimUtf8(*deviceIdOpt));
            res["paired"] = Value(true);
            res["has_ble_token"] = Value(true);
            return Value(std::move(res));
        }

        outErr = RpcError::Make(kErrMethodNotFound, "METHOD_NOT_FOUND",
            "Unknown display method: display." + std::string(action));
        return Value(nullptr);
    }

    Value ControlRpcDispatcher::SerializeLayoutSnapshot(LayoutStateInfo const& l)
    {
        Object out;
        Array tiles;
        for (auto const& d : l.displays)
        {
            Object to;
            to["id"] = Value(d.id);
            to["name"] = Value(d.name);
            to["host_id"] = Value(EnsureHostIdPrefix(d.hostId));
            to["host_index"] = Value(static_cast<int64_t>(HostIndexFromOs(d.hostOs)));
            to["x_mm"] = Value(static_cast<int64_t>(std::llround(d.xMm)));
            to["y_mm"] = Value(static_cast<int64_t>(std::llround(d.yMm)));
            to["w_mm"] = Value(static_cast<int64_t>(std::max<int64_t>(0, std::llround(d.widthMm))));
            to["h_mm"] = Value(static_cast<int64_t>(std::max<int64_t>(0, std::llround(d.heightMm))));
            tiles.push_back(Value(std::move(to)));
        }
        out["tiles"] = Value(std::move(tiles));
        out["local_seam_warp"] = Value(l.localSeamWarpEnabled);
        out["seam_warp_recommended"] = Value(l.localSeamWarpRecommended);
        out["calibration_active"] = Value(l.calibrationActive);
        out["calibration_initiator"] = Value(l.calibrationIsInitiator);
        out["calibration_available"] = Value(l.canStartCalibration);
        out["can_undo"] = Value(l.canUndo);
        return Value(std::move(out));
    }

    Value ControlRpcDispatcher::HandleLayoutMethod(
        std::string_view action,
        Object const& params,
        std::optional<RpcError>& outErr)
    {
        bool const dryRun = GetOptionalBoolParam(params, "dry_run").value_or(false);

        if (action == "get")
        {
            return SerializeLayoutSnapshot(m_host.GetLayoutState());
        }
        if (action == "move" || action == "commit")
        {
            auto const* movesVal = FindParam(params, "moves");
            auto const* arr = movesVal ? movesVal->AsArray() : nullptr;
            if (!arr || arr->empty())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "layout." + std::string(action) + " requires non-empty 'moves' array");
                return Value(nullptr);
            }
            auto const currentLayout = m_host.GetLayoutState();
            std::vector<LayoutMoveSpec> specs;
            specs.reserve(arr->size());

            auto findCurrentTile = [&](std::string_view idOrKey) -> LayoutDisplayItem const* {
                std::string const trimmed = TrimUtf8(idOrKey);
                std::string_view const stripped = StripCanonicalPrefix(trimmed);
                for (auto const& d : currentLayout.displays)
                {
                    if (d.id == trimmed || d.displayKey == trimmed || d.displayKey == stripped)
                        return &d;
                }
                for (auto const& d : currentLayout.displays)
                {
                    if (EqualsIgnoreCaseAscii(d.name, trimmed)) return &d;
                }
                return nullptr;
            };

            for (auto const& item : *arr)
            {
                auto const* o = item.AsObject();
                if (!o)
                {
                    outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "each move entry must be an object");
                    return Value(nullptr);
                }
                auto idOpt = GetOptionalStringParam(*o, "id");
                if (!idOpt || TrimUtf8(*idOpt).empty())
                {
                    outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "each move entry requires 'id'");
                    return Value(nullptr);
                }
                auto xOpt = GetOptionalDoubleParam(*o, "x_mm");
                auto yOpt = GetOptionalDoubleParam(*o, "y_mm");
                auto dxOpt = GetOptionalDoubleParam(*o, "dx_mm");
                auto dyOpt = GetOptionalDoubleParam(*o, "dy_mm");

                LayoutDisplayItem const* tile = findCurrentTile(*idOpt);
                LayoutMoveSpec spec{};
                spec.id = tile ? tile->id : TrimUtf8(*idOpt);

                if (xOpt.has_value() && yOpt.has_value())
                {
                    spec.xMm = *xOpt;
                    spec.yMm = *yOpt;
                }
                else if (dxOpt.has_value() || dyOpt.has_value())
                {
                    if (!tile)
                    {
                        outErr = RpcError::Make(kErrTargetResolution, "NOT_FOUND",
                            "Layout display tile not found for relative move: " + *idOpt);
                        return Value(nullptr);
                    }
                    spec.xMm = tile->xMm + dxOpt.value_or(0.0);
                    spec.yMm = tile->yMm + dyOpt.value_or(0.0);
                }
                else
                {
                    outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                        "each move requires ('x_mm','y_mm') or ('dx_mm','dy_mm')");
                    return Value(nullptr);
                }
                specs.push_back(std::move(spec));
            }

            bool const isCommit = (action == "commit");
            bool const applyToSystem = GetOptionalBoolParam(params, "apply_to_system").value_or(isCommit);
            if (!dryRun)
            {
                auto outcome = m_host.ApplyLayoutMoves(specs, isCommit, applyToSystem);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT",
                        "layout." + std::string(action) + " failed"));
                    return Value(nullptr);
                }
                Object ev;
                ev["committed"] = Value(isCommit);
                ev["count"] = Value(static_cast<int64_t>(specs.size()));
                EmitEvent("layout", "layout.changed", false, std::move(ev));
            }
            Object res;
            res["applied"] = Value(!dryRun);
            res["committed"] = Value(isCommit);
            res["count"] = Value(static_cast<int64_t>(specs.size()));
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "undo")
        {
            if (!dryRun)
            {
                auto outcome = m_host.UndoLayout();
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT", "layout.undo failed"));
                    return Value(nullptr);
                }
                EmitEvent("layout", "layout.changed", false, Object{ { "undone", Value(true) } });
            }
            Object res;
            res["undone"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "set_seam_warp")
        {
            auto enabledOpt = GetOptionalBoolParam(params, "enabled");
            if (!enabledOpt.has_value())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "layout.set_seam_warp requires boolean 'enabled'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.SetLocalSeamWarp(*enabledOpt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "layout.set_seam_warp failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["local_seam_warp"] = Value(*enabledOpt);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "calibrate_start" || action == "calibrate_finish" || action == "calibrate_cancel")
        {
            if (!dryRun)
            {
                ActionOutcome outcome = (action == "calibrate_start")
                    ? m_host.StartCalibration()
                    : (action == "calibrate_finish")
                        ? m_host.FinishCalibration()
                        : m_host.CancelCalibration();
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT",
                        "layout." + std::string(action) + " failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["action"] = Value("layout." + std::string(action));
            res["ok"] = Value(true);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        outErr = RpcError::Make(kErrMethodNotFound, "METHOD_NOT_FOUND",
            "Unknown layout method: layout." + std::string(action));
        return Value(nullptr);
    }

    Value ControlRpcDispatcher::SerializeTopologySnapshot(TopologyStateInfo const& t)
    {
        Object out;
        Array monitors;
        for (auto const& m : t.monitors)
        {
            Object mo;
            mo["id"] = Value(m.id);
            if (!m.localDisplayId.empty()) mo["display_id"] = Value(m.localDisplayId);
            mo["name"] = Value(m.name);
            mo["pnp"] = Value(m.pnp);
            mo["week"] = Value(std::max(0, m.week));
            mo["year"] = Value(std::max(0, m.year));
            mo["mm_w"] = Value(static_cast<int64_t>(std::max<int64_t>(0, std::llround(m.mmW))));
            mo["mm_h"] = Value(static_cast<int64_t>(std::max<int64_t>(0, std::llround(m.mmH))));
            mo["px_w"] = Value(std::max(0, m.pxW));
            mo["px_h"] = Value(std::max(0, m.pxH));
            mo["hz"] = Value(std::max(0, m.hz));
            mo["portrait"] = Value(m.portrait);
            mo["builtin"] = Value(m.builtin);
            mo["merged"] = Value(m.merged);
            mo["needs_active_choice"] = Value(m.needsActiveChoice);
            if (m.suspectGroup != 0u)
            {
                mo["suspect_group_id"] = Value(std::to_string(m.suspectGroup));
            }
            mo["suspect_is_split_prompt"] = Value(false);
            mo["suspect_hint"] = Value(m.suspectHint);
            mo["off"] = Value(m.off);
            mo["offline"] = Value(m.offline);
            mo["active_on_local"] = Value(m.activeOnLocal);
            mo["connected_locally"] = Value(m.connectedLocally);
            mo["hardware_switch_kind"] = Value(m.hardwareSwitchKind);
            mo["needs_smart_pairing"] = Value(m.needsSmartPairing);
            if (m.remoteLight.has_value())
            {
                mo["remote_brightness"] = Value(std::clamp(*m.remoteLight, 0, 100));
            }
            Array ports;
            for (auto const& p : m.ports)
            {
                Object po;
                po["id"] = Value(p.id);
                po["label"] = Value(p.label);
                po["kind"] = Value(p.kind);
                po["host"] = Value(p.host);
                po["confirmed"] = Value(p.confirmed);
                po["active"] = Value(p.active);
                po["detected"] = Value(p.detected);
                po["can_activate"] = Value(p.canActivate);
                ports.push_back(Value(std::move(po)));
            }
            mo["ports"] = Value(std::move(ports));
            monitors.push_back(Value(std::move(mo)));
        }
        out["monitors"] = Value(std::move(monitors));

        Array hosts;
        for (auto const& h : t.hosts)
        {
            Object ho;
            ho["id"] = Value(EnsureHostIdPrefix(h.id.empty() ? h.hostId : h.id));
            ho["host_index"] = Value(static_cast<int64_t>(HostIndexFromOs(h.os)));
            ho["name"] = Value(h.name);
            ho["local"] = Value(h.local);
            ho["online"] = Value(h.online);
            hosts.push_back(Value(std::move(ho)));
        }
        out["hosts"] = Value(std::move(hosts));
        out["suspect_count"] = Value(static_cast<int64_t>(t.suspectCount));
        if (t.undoMergeMonitorId.has_value() && !t.undoMergeMonitorId->empty())
        {
            out["undo_merge_id"] = Value(*t.undoMergeMonitorId);
        }
        return Value(std::move(out));
    }

    Value ControlRpcDispatcher::HandleTopologyMethod(
        std::string_view action,
        Object const& params,
        std::optional<RpcError>& outErr)
    {
        bool const dryRun = GetOptionalBoolParam(params, "dry_run").value_or(false);

        if (action == "get")
        {
            return SerializeTopologySnapshot(m_host.GetTopologyState());
        }
        if (action == "merge")
        {
            auto suspectOpt = GetOptionalUintOrStringIdParam(params, "suspect_id");
            std::string idA;
            std::string idB;
            if (auto const* idsVal = FindParam(params, "ids"); idsVal && idsVal->IsArray())
            {
                auto const& arr = *idsVal->AsArray();
                if (arr.size() >= 2u && arr[0].IsString() && arr[1].IsString())
                {
                    idA = TrimUtf8(arr[0].AsString());
                    idB = TrimUtf8(arr[1].AsString());
                }
            }
            if (!suspectOpt.has_value() && (idA.empty() || idB.empty()))
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "topology.merge requires 'suspect_id' or two-element 'ids' array");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.MergeTopologyMonitors(suspectOpt, idA, idB);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT", "topology.merge failed"));
                    return Value(nullptr);
                }
                EmitEvent("display", "display.topology_changed", true, Object{});
            }
            Object res;
            res["merged"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "separate")
        {
            auto suspectOpt = GetOptionalUintOrStringIdParam(params, "suspect_id");
            if (!suspectOpt.has_value() || *suspectOpt == 0u)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "topology.separate requires valid 'suspect_id'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.SeparateTopologySuspect(*suspectOpt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT", "topology.separate failed"));
                    return Value(nullptr);
                }
                EmitEvent("display", "display.topology_changed", true, Object{});
            }
            Object res;
            res["separated"] = Value(!dryRun);
            res["suspect_id"] = Value(static_cast<int64_t>(*suspectOpt));
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "split")
        {
            auto monOpt = GetOptionalStringParam(params, "monitor_id");
            if (!monOpt || TrimUtf8(*monOpt).empty())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "topology.split requires 'monitor_id'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.SplitTopologyMonitor(TrimUtf8(*monOpt));
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT", "topology.split failed"));
                    return Value(nullptr);
                }
                EmitEvent("display", "display.topology_changed", true, Object{});
            }
            Object res;
            res["split"] = Value(!dryRun);
            res["monitor_id"] = Value(TrimUtf8(*monOpt));
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "wire")
        {
            auto monOpt = GetOptionalStringParam(params, "monitor_id");
            auto portOpt = GetOptionalStringParam(params, "port_id");
            auto hostOpt = GetOptionalStringParam(params, "host");
            if (!monOpt || !portOpt || !hostOpt)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "topology.wire requires 'monitor_id', 'port_id', and 'host'");
                return Value(nullptr);
            }
            std::string const host = ToLowerAscii(TrimUtf8(*hostOpt));
            if (host != "mac" && host != "win" && host != "none")
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "host must be 'mac', 'win', or 'none'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.WireTopologyPort(TrimUtf8(*monOpt), TrimUtf8(*portOpt), host);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT", "topology.wire failed"));
                    return Value(nullptr);
                }
                EmitEvent("display", "display.topology_changed", true, Object{});
            }
            Object res;
            res["wired"] = Value(!dryRun);
            res["monitor_id"] = Value(TrimUtf8(*monOpt));
            res["port_id"] = Value(TrimUtf8(*portOpt));
            res["host"] = Value(host);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "activate")
        {
            auto monOpt = GetOptionalStringParam(params, "monitor_id");
            auto portOpt = GetOptionalStringParam(params, "port_id");
            std::string const mode = ToLowerAscii(TrimUtf8(GetOptionalStringParam(params, "mode").value_or("auto")));
            if (!monOpt || !portOpt || (mode != "auto" && mode != "hardware" && mode != "mark_only"))
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "topology.activate requires 'monitor_id', 'port_id', and mode in {'auto','hardware','mark_only'}");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.ActivateTopologyPort(TrimUtf8(*monOpt), TrimUtf8(*portOpt), mode);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "topology.activate failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["activated"] = Value(!dryRun);
            res["monitor_id"] = Value(TrimUtf8(*monOpt));
            res["port_id"] = Value(TrimUtf8(*portOpt));
            res["mode"] = Value(mode);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "set_brightness")
        {
            auto monOpt = GetOptionalStringParam(params, "monitor_id");
            auto valOpt = GetOptionalIntParam(params, "value");
            if (!monOpt || !valOpt.has_value() || *valOpt < 0 || *valOpt > 100)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "topology.set_brightness requires 'monitor_id' and 'value' in 0..100");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.SetTopologyMonitorBrightness(TrimUtf8(*monOpt), static_cast<int>(*valOpt));
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "topology.set_brightness failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["monitor_id"] = Value(TrimUtf8(*monOpt));
            res["value"] = Value(*valOpt);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "port_add")
        {
            auto monOpt = GetOptionalStringParam(params, "monitor_id");
            std::string const kind = ToLowerAscii(TrimUtf8(GetOptionalStringParam(params, "kind").value_or("hdmi")));
            if (!monOpt || (kind != "hdmi" && kind != "dp" && kind != "usbc" && kind != "other"))
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "topology.port_add requires 'monitor_id' and kind in {'hdmi','dp','usbc','other'}");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.AddTopologyPort(TrimUtf8(*monOpt), kind);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT", "topology.port_add failed"));
                    return Value(nullptr);
                }
                if (auto labelOpt = GetOptionalStringParam(params, "label");
                    labelOpt && !TrimUtf8(*labelOpt).empty() && outcome.data.has_value())
                {
                    if (auto it = outcome.data->find("port_id"); it != outcome.data->end() && it->second.IsString())
                    {
                        (void)m_host.LabelTopologyPort(TrimUtf8(*monOpt), it->second.AsString(), TrimUtf8(*labelOpt));
                    }
                }
                EmitEvent("display", "display.topology_changed", true, Object{});
            }
            Object res;
            res["added"] = Value(!dryRun);
            res["monitor_id"] = Value(TrimUtf8(*monOpt));
            res["kind"] = Value(kind);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "port_label")
        {
            auto monOpt = GetOptionalStringParam(params, "monitor_id");
            auto portOpt = GetOptionalStringParam(params, "port_id");
            auto labelOpt = GetOptionalStringParam(params, "label");
            if (!monOpt || !portOpt || !labelOpt || TrimUtf8(*labelOpt).empty())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "topology.port_label requires 'monitor_id', 'port_id', and non-empty 'label'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.LabelTopologyPort(TrimUtf8(*monOpt), TrimUtf8(*portOpt), TrimUtf8(*labelOpt));
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT", "topology.port_label failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["monitor_id"] = Value(TrimUtf8(*monOpt));
            res["port_id"] = Value(TrimUtf8(*portOpt));
            res["label"] = Value(TrimUtf8(*labelOpt));
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "port_remove")
        {
            auto monOpt = GetOptionalStringParam(params, "monitor_id");
            auto portOpt = GetOptionalStringParam(params, "port_id");
            if (!monOpt || !portOpt)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "topology.port_remove requires 'monitor_id' and 'port_id'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.RemoveTopologyPort(TrimUtf8(*monOpt), TrimUtf8(*portOpt));
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT", "topology.port_remove failed"));
                    return Value(nullptr);
                }
                EmitEvent("display", "display.topology_changed", true, Object{});
            }
            Object res;
            res["removed"] = Value(!dryRun);
            res["monitor_id"] = Value(TrimUtf8(*monOpt));
            res["port_id"] = Value(TrimUtf8(*portOpt));
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        outErr = RpcError::Make(kErrMethodNotFound, "METHOD_NOT_FOUND",
            "Unknown topology method: topology." + std::string(action));
        return Value(nullptr);
    }

    Value ControlRpcDispatcher::SerializePeerSnapshot(PeerStatusInfo const& p)
    {
        Object out;
        out["local_host_id"] = Value(EnsureHostIdPrefix(p.localHostId));
        out["local_host_name"] = Value(p.localHostName);
        out["local_platform"] = Value(NormalizePlatformString(p.localOs));
        out["scanning"] = Value(p.scanning);
        out["status"] = Value(p.status);
        out["connected"] = Value(p.controlConnected);

        Array active;
        if (!p.peerHostId.empty() && (p.controlConnected || p.paired))
        {
            Object a;
            a["id"] = Value(EnsureHostIdPrefix(p.peerHostId));
            a["device_id"] = Value(p.peerHostId);
            a["name"] = Value(p.peerHostName);
            a["detail"] = Value(p.peerActiveIp);
            a["platform"] = Value(NormalizePlatformString(p.peerOs));
            a["host_index"] = Value(PeerHostIndexFromOs(p.peerOs));
            if (!p.peerActiveIp.empty()) a["address"] = Value(p.peerActiveIp);
            a["link"] = Value(p.wired ? "ethernet" : (p.controlConnected ? "wifi" : ""));
            a["connected"] = Value(p.controlConnected);
            a["trusted"] = Value(p.paired);
            Array actions;
            if (p.controlConnected) actions.push_back(Value("disconnect"));
            else actions.push_back(Value("reconnect"));
            actions.push_back(Value("forget"));
            a["actions"] = Value(std::move(actions));
            if (p.rttMs >= 0) a["rtt_us"] = Value(p.rttMs * 1000);
            active.push_back(Value(std::move(a)));
        }
        out["active"] = Value(std::move(active));

        Array nearby;
        for (auto const& d : p.discovered)
        {
            Object o;
            o["id"] = Value(EnsureHostIdPrefix(d.id.empty() ? d.hostId : d.id));
            o["device_id"] = Value(d.hostId);
            o["name"] = Value(d.name);
            o["detail"] = Value(d.ip);
            o["platform"] = Value(NormalizePlatformString(d.os));
            o["host_index"] = Value(PeerHostIndexFromOs(d.os));
            if (!d.ip.empty()) o["address"] = Value(d.ip);
            o["link"] = Value(d.wiredHint ? "ethernet" : "wifi");
            o["connected"] = Value(false);
            o["trusted"] = Value(false);
            Array actions;
            actions.push_back(Value("connect"));
            o["actions"] = Value(std::move(actions));
            if (d.rttMs >= 0) o["rtt_us"] = Value(d.rttMs * 1000);
            nearby.push_back(Value(std::move(o)));
        }
        out["nearby"] = Value(std::move(nearby));

        Array trusted;
        for (auto const& t : p.trusted)
        {
            Object o;
            o["id"] = Value(EnsureHostIdPrefix(t.id.empty() ? t.hostId : t.id));
            o["device_id"] = Value(t.hostId);
            o["name"] = Value(t.name);
            o["detail"] = Value(t.lastIp);
            o["platform"] = Value(NormalizePlatformString(t.os));
            o["host_index"] = Value(PeerHostIndexFromOs(t.os));
            if (!t.lastIp.empty()) o["address"] = Value(t.lastIp);
            o["link"] = Value("");
            o["connected"] = Value(t.connected);
            o["trusted"] = Value(true);
            Array actions;
            if (!t.connected) actions.push_back(Value("resumeSlot"));
            actions.push_back(Value("forget"));
            o["actions"] = Value(std::move(actions));
            trusted.push_back(Value(std::move(o)));
        }
        out["trusted"] = Value(std::move(trusted));

        Array pending;
        if (p.pendingTrust.has_value())
        {
            auto const& pt = *p.pendingTrust;
            Object o;
            o["id"] = Value(EnsureHostIdPrefix(pt.id.empty() ? pt.hostId : pt.id));
            o["device_id"] = Value(pt.hostId);
            o["name"] = Value(pt.name);
            o["detail"] = Value(pt.ip);
            o["platform"] = Value(NormalizePlatformString(pt.os));
            o["host_index"] = Value(PeerHostIndexFromOs(pt.os));
            if (!pt.ip.empty()) o["address"] = Value(pt.ip);
            o["link"] = Value("");
            o["connected"] = Value(false);
            o["trusted"] = Value(false);
            Array actions;
            actions.push_back(Value("approve"));
            actions.push_back(Value("reject"));
            o["actions"] = Value(std::move(actions));
            pending.push_back(Value(std::move(o)));
        }
        out["pending_requests"] = Value(std::move(pending));

        Array relays;
        for (auto const& r : p.relayDisplays)
        {
            Object o;
            o["id"] = Value(r.displayKey.rfind("disp:", 0) == 0 ? r.displayKey : ("disp:" + r.displayKey));
            o["title"] = Value(r.displayName);
            o["detail"] = Value(r.peerHostName);
            Array actions;
            if (r.canPullBack) actions.push_back(Value("pull"));
            if (r.canPushToPeer) actions.push_back(Value("push"));
            o["actions"] = Value(std::move(actions));
            relays.push_back(Value(std::move(o)));
        }
        out["relay_displays"] = Value(std::move(relays));
        return Value(std::move(out));
    }

    Value ControlRpcDispatcher::HandlePeerMethod(
        std::string_view action,
        Object const& params,
        std::optional<RpcError>& outErr)
    {
        bool const dryRun = GetOptionalBoolParam(params, "dry_run").value_or(false);

        if (action == "status")
        {
            return SerializePeerSnapshot(m_host.GetPeerStatus());
        }
        if (action == "scan")
        {
            if (!dryRun)
            {
                auto outcome = m_host.ScanPeers();
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "PEER_UNAVAILABLE", "peer.scan failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["scanning"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "connect")
        {
            auto hostId = GetOptionalStringParam(params, "host_id");
            auto address = GetOptionalStringParam(params, "address");
            if (!hostId && !address)
            {
                if (auto target = GetOptionalStringParam(params, "target"); target && !TrimUtf8(*target).empty())
                {
                    std::string const t = TrimUtf8(*target);
                    if (t.rfind("host:", 0) == 0) hostId = t;
                    else address = t;
                }
            }
            if ((!hostId || TrimUtf8(*hostId).empty()) && (!address || TrimUtf8(*address).empty()))
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "peer.connect requires 'host_id', 'address', or 'target'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.ConnectPeer(
                    hostId ? std::optional<std::string_view>(*hostId) : std::nullopt,
                    address ? std::optional<std::string_view>(*address) : std::nullopt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "PEER_UNAVAILABLE", "peer.connect failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["connecting"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "disconnect" || action == "reconnect")
        {
            if (!dryRun)
            {
                ActionOutcome outcome = (action == "disconnect")
                    ? m_host.DisconnectPeer()
                    : m_host.ReconnectPeer();
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "PEER_UNAVAILABLE",
                        "peer." + std::string(action) + " failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["ok"] = Value(true);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "resume_slot")
        {
            auto slot = GetOptionalStringParam(params, "slot");
            if (!slot) slot = GetOptionalStringParam(params, "host_id");
            if (!slot || TrimUtf8(*slot).empty())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "peer.resume_slot requires 'slot' or 'host_id'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.ResumeTrustedPeerSlot(TrimUtf8(*slot));
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "peer.resume_slot failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["resumed"] = Value(!dryRun);
            res["slot"] = Value(TrimUtf8(*slot));
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "approve" || action == "reject")
        {
            auto hostId = GetOptionalStringParam(params, "host_id");
            if (!dryRun)
            {
                ActionOutcome outcome = (action == "approve")
                    ? m_host.ApprovePendingPeer(hostId ? std::optional<std::string_view>(*hostId) : std::nullopt)
                    : m_host.RejectPendingPeer(hostId ? std::optional<std::string_view>(*hostId) : std::nullopt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT",
                        "peer." + std::string(action) + " failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res[action == "approve" ? "approved" : "rejected"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "forget")
        {
            auto hostId = GetOptionalStringParam(params, "host_id");
            if (!hostId || TrimUtf8(*hostId).empty())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "peer.forget requires 'host_id'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.ForgetTrustedPeer(TrimUtf8(*hostId));
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "peer.forget failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["forgotten"] = Value(!dryRun);
            res["host_id"] = Value(TrimUtf8(*hostId));
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "ddc_pull" || action == "ddc_push")
        {
            auto displayId = GetOptionalStringParam(params, "display_id");
            if (!displayId) displayId = GetOptionalStringParam(params, "target");
            std::optional<uint32_t> inputCode;
            if (action == "ddc_push")
            {
                if (auto const* iv = FindParam(params, "input"); iv && !iv->IsNull())
                {
                    auto parsed = ParseInputCode(*iv, /*isSmart=*/false);
                    if (!parsed)
                    {
                        outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid input for peer.ddc_push");
                        return Value(nullptr);
                    }
                    inputCode = parsed->second;
                }
            }
            if (!dryRun)
            {
                ActionOutcome outcome = (action == "ddc_pull")
                    ? m_host.PeerDdcPull(displayId ? std::optional<std::string_view>(*displayId) : std::nullopt)
                    : m_host.PeerDdcPush(displayId ? std::optional<std::string_view>(*displayId) : std::nullopt, inputCode);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED",
                        "peer." + std::string(action) + " failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["ok"] = Value(true);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        outErr = RpcError::Make(kErrMethodNotFound, "METHOD_NOT_FOUND",
            "Unknown peer method: peer." + std::string(action));
        return Value(nullptr);
    }

    Value ControlRpcDispatcher::SerializeKvmSnapshot(KvmStatusInfo const& k)
    {
        Object out;
        out["enabled"] = Value(k.crossingActive && k.enabled);
        out["locked"] = Value(k.cursorLocked);
        out["switch_focus_follow"] = Value(k.switchFocusFollow);
        if (!k.activeFocusHostId.empty())
        {
            out["active_focus_host_id"] = Value(EnsureHostIdPrefix(k.activeFocusHostId));
        }
        out["toggle_hotkey"] = Value(k.toggleHotkey);
        out["recording_hotkey"] = Value(false);
        if (k.mouseSpeedPercent.has_value())
        {
            out["mouse_speed_percent"] = Value(static_cast<int64_t>(*k.mouseSpeedPercent));
        }
        if (k.sourceMouseSpeedPercent.has_value())
        {
            out["source_mouse_speed_percent"] = Value(static_cast<int64_t>(*k.sourceMouseSpeedPercent));
        }
        std::string svcStatus = "not_installed";
        if (k.inputServiceConnected) svcStatus = "connected";
        else if (k.inputServiceRunning) svcStatus = "running";
        else if (k.inputServiceInstalled) svcStatus = "installed";
        out["service_status"] = Value(svcStatus);
        out["permission_ok"] = Value(k.inputServiceConnected || k.inputServiceInstalled);
        out["polling_hz"] = Value(std::max(0, k.pollingHz));
        out["backend"] = Value("rustCoreV3");
        out["rows"] = Value(Array{});
        return Value(std::move(out));
    }

    Value ControlRpcDispatcher::HandleKvmMethod(
        std::string_view action,
        Object const& params,
        std::optional<RpcError>& outErr)
    {
        bool const dryRun = GetOptionalBoolParam(params, "dry_run").value_or(false);

        if (action == "status")
        {
            return SerializeKvmSnapshot(m_host.GetKvmStatus());
        }
        if (action == "set_crossing" || action == "set_focus_follow")
        {
            auto enabledOpt = GetOptionalBoolParam(params, "enabled");
            if (!enabledOpt.has_value())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "kvm." + std::string(action) + " requires boolean 'enabled'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                ActionOutcome outcome = (action == "set_crossing")
                    ? m_host.SetKvmCrossing(*enabledOpt)
                    : m_host.SetKvmFocusFollow(*enabledOpt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrInternalError, "INTERNAL_ERROR",
                        "kvm." + std::string(action) + " failed"));
                    return Value(nullptr);
                }
                EmitEvent("kvm", "kvm.state_changed", false, Object{ { "enabled", Value(*enabledOpt) } });
            }
            Object res;
            res["enabled"] = Value(*enabledOpt);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "set_lock")
        {
            auto lockedOpt = GetOptionalBoolParam(params, "locked");
            if (!lockedOpt.has_value())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "kvm.set_lock requires boolean 'locked'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.SetKvmLock(*lockedOpt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT", "kvm.set_lock failed"));
                    return Value(nullptr);
                }
                EmitEvent("kvm", "kvm.state_changed", false, Object{ { "locked", Value(*lockedOpt) } });
            }
            Object res;
            res["locked"] = Value(*lockedOpt);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "reclaim")
        {
            if (!dryRun)
            {
                auto outcome = m_host.ReclaimKvmCursor();
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "kvm.reclaim failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["reclaimed"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "set_mouse_speed")
        {
            auto pctOpt = GetOptionalIntParam(params, "percent");
            if (!pctOpt.has_value() || *pctOpt < 25 || *pctOpt > 200)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "kvm.set_mouse_speed requires integer 'percent' in 25..200");
                return Value(nullptr);
            }
            auto peerId = GetOptionalStringParam(params, "peer_id");
            if (!dryRun)
            {
                auto outcome = m_host.SetKvmMouseSpeed(
                    peerId ? std::optional<std::string_view>(*peerId) : std::nullopt,
                    static_cast<uint32_t>(*pctOpt));
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT", "kvm.set_mouse_speed failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["percent"] = Value(*pctOpt);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "focus_host")
        {
            auto hostId = GetOptionalStringParam(params, "host_id");
            if (!hostId || TrimUtf8(*hostId).empty())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "kvm.focus_host requires 'host_id'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.FocusKvmHost(TrimUtf8(*hostId));
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "PEER_UNAVAILABLE", "kvm.focus_host failed"));
                    return Value(nullptr);
                }
                EmitEvent("kvm", "kvm.focus_changed", false, Object{ { "host_id", Value(TrimUtf8(*hostId)) } });
            }
            Object res;
            res["host_id"] = Value(TrimUtf8(*hostId));
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        outErr = RpcError::Make(kErrMethodNotFound, "METHOD_NOT_FOUND",
            "Unknown kvm method: kvm." + std::string(action));
        return Value(nullptr);
    }

    Value ControlRpcDispatcher::SerializeClipboardSnapshot(
        ClipboardStatusInfo const& st,
        std::vector<EngineHistory::ClipboardEntry> const& history,
        bool includeHistory)
    {
        Object out;
        out["enabled"] = Value(st.enabled);
        out["default_paste_directory"] = Value(st.defaultPasteDirectory);
        if (st.remoteFileArmed)
        {
            Object armed;
            armed["id"] = Value("clip:armed");
            armed["title"] = Value(st.armedFirstName.empty() ? "远程文件" : st.armedFirstName);
            armed["detail"] = Value(std::to_string(st.armedItemCount) + " 项待粘贴");
            armed["kind"] = Value(st.armedHasDirs ? "folder" : "file");
            armed["total_bytes"] = Value(st.armedKnownBytes);
            armed["item_count"] = Value(std::max(0, st.armedItemCount));
            armed["timestamp_ms"] = Value(CurrentUtcMs());
            out["armed_offer"] = Value(std::move(armed));
        }
        Array histArr;
        if (includeHistory)
        {
            size_t const cap = std::min(history.size(), EngineHistory::kMaxClipboardHistory);
            for (size_t i = 0; i < cap; ++i)
            {
                histArr.push_back(SerializeClipboardHistoryItem(history[i]));
            }
        }
        out["history"] = Value(std::move(histArr));
        out["sharing_rows"] = Value(Array{});
        out["directory_rows"] = Value(Array{});
        return Value(std::move(out));
    }

    Value ControlRpcDispatcher::HandleClipboardMethod(
        std::string_view action,
        Object const& params,
        std::optional<RpcError>& outErr)
    {
        bool const dryRun = GetOptionalBoolParam(params, "dry_run").value_or(false);

        if (action == "status")
        {
            // clipboard.status is read-only (R); never leak sensitive clipboard history items here.
            return SerializeClipboardSnapshot(m_host.GetClipboardStatus(), {}, /*includeHistory=*/false);
        }
        if (action == "history")
        {
            size_t limit = EngineHistory::kMaxClipboardHistory;
            if (auto limOpt = GetOptionalIntParam(params, "limit"))
            {
                if (*limOpt <= 0 || *limOpt > 100)
                {
                    outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "limit must be in 1..100");
                    return Value(nullptr);
                }
                limit = std::min<size_t>(static_cast<size_t>(*limOpt), EngineHistory::kMaxClipboardHistory);
            }
            auto const items = m_host.GetClipboardHistory(limit);
            Array arr;
            for (auto const& item : items) arr.push_back(SerializeClipboardHistoryItem(item));
            Object res;
            res["count"] = Value(static_cast<int64_t>(arr.size()));
            res["history"] = Value(std::move(arr));
            return Value(std::move(res));
        }
        if (action == "set_enabled")
        {
            auto enabledOpt = GetOptionalBoolParam(params, "enabled");
            if (!enabledOpt.has_value())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "clipboard.set_enabled requires boolean 'enabled'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.SetClipboardEnabled(*enabledOpt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "clipboard.set_enabled failed"));
                    return Value(nullptr);
                }
                EmitEvent("clipboard", "clipboard.state_changed", false, Object{ { "enabled", Value(*enabledOpt) } });
            }
            Object res;
            res["enabled"] = Value(*enabledOpt);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "set_paste_dir")
        {
            auto pathOpt = GetOptionalStringParam(params, "path");
            if (!pathOpt || TrimUtf8(*pathOpt).empty())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "clipboard.set_paste_dir requires non-empty 'path'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.SetClipboardPasteDir(TrimUtf8(*pathOpt));
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "clipboard.set_paste_dir failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["default_paste_directory"] = Value(TrimUtf8(*pathOpt));
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "paste_armed")
        {
            auto destDir = GetOptionalStringParam(params, "dest_dir");
            if (!dryRun)
            {
                auto outcome = m_host.PasteArmedRemoteFiles(
                    destDir ? std::optional<std::string_view>(*destDir) : std::nullopt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT", "clipboard.paste_armed failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["pasted"] = Value(!dryRun);
            if (destDir) res["dest_dir"] = Value(*destDir);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "discard_armed")
        {
            if (!dryRun)
            {
                auto outcome = m_host.DiscardArmedRemoteFiles();
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "clipboard.discard_armed failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["discarded"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "copy_item")
        {
            auto entryIdOpt = GetOptionalUintOrStringIdParam(params, "entry_id", "clip:");
            if (!entryIdOpt.has_value() || *entryIdOpt == 0u)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "clipboard.copy_item requires valid 'entry_id'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.CopyClipboardHistoryItem(*entryIdOpt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "clipboard.copy_item failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["copied"] = Value(!dryRun);
            res["entry_id"] = Value(EngineHistory::FormatClipboardEntryId(*entryIdOpt));
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "clear_history")
        {
            if (!dryRun)
            {
                auto outcome = m_host.ClearClipboardHistory();
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "clipboard.clear_history failed"));
                    return Value(nullptr);
                }
                EmitEvent("clipboard", "clipboard.history_cleared", false, Object{});
            }
            Object res;
            res["cleared"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "open_paste_dir")
        {
            auto pathOpt = GetOptionalStringParam(params, "path");
            if (!dryRun)
            {
                auto outcome = m_host.OpenClipboardPasteDir(
                    pathOpt ? std::optional<std::string_view>(*pathOpt) : std::nullopt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrGuiNotConnected, "GUI_NOT_CONNECTED", "clipboard.open_paste_dir failed"));
                    return Value(nullptr);
                }
                if (outcome.data.has_value())
                {
                    Object res = *outcome.data;
                    res["opened"] = Value(true);
                    return Value(std::move(res));
                }
            }
            Object res;
            res["opened"] = Value(!dryRun);
            if (pathOpt) res["path"] = Value(*pathOpt);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        outErr = RpcError::Make(kErrMethodNotFound, "METHOD_NOT_FOUND",
            "Unknown clipboard method: clipboard." + std::string(action));
        return Value(nullptr);
    }

    Value ControlRpcDispatcher::SerializeTransferSnapshot(
        std::vector<EngineHistory::TransferEntry> const& entries,
        std::string const& defaultPasteDir,
        bool protocolV3)
    {
        Object out;
        Array active;
        Array finished;
        for (auto const& e : entries)
        {
            bool const isFin = (e.phase == EngineHistory::TransferPhaseKind::Completed
                || e.phase == EngineHistory::TransferPhaseKind::Failed
                || e.phase == EngineHistory::TransferPhaseKind::Cancelled);
            if (isFin)
            {
                if (finished.size() < EngineHistory::kMaxFinishedTransfers)
                {
                    finished.push_back(SerializeTransferItem(e));
                }
            }
            else
            {
                active.push_back(SerializeTransferItem(e));
            }
        }
        out["active"] = Value(std::move(active));
        out["finished"] = Value(std::move(finished));
        out["default_paste_directory"] = Value(defaultPasteDir);
        out["protocol"] = Value(protocolV3 ? "v3-blake3-lz4" : "v2-legacy");
        return Value(std::move(out));
    }

    Value ControlRpcDispatcher::HandleTransferMethod(
        std::string_view action,
        Object const& params,
        std::optional<RpcError>& outErr)
    {
        bool const dryRun = GetOptionalBoolParam(params, "dry_run").value_or(false);

        if (action == "list")
        {
            bool const includeFinished = GetOptionalBoolParam(params, "include_finished").value_or(false);
            auto const entries = m_host.ListTransfers(includeFinished);
            auto const clipSt = m_host.GetClipboardStatus();
            auto const diag = m_host.BuildDiagReport(false);
            return SerializeTransferSnapshot(entries, clipSt.defaultPasteDirectory, diag.transferProtocolV3);
        }

        if (action == "pause" || action == "resume" || action == "cancel"
            || action == "dismiss" || action == "reveal")
        {
            std::string tid;
            if (auto s = GetOptionalStringParam(params, "transfer_id")) tid = TrimUtf8(*s);
            else if (auto n = GetOptionalIntParam(params, "transfer_id"); n && *n > 0)
                tid = EngineHistory::FormatTransferEntryId(static_cast<uint32_t>(*n));
            if (tid.empty())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "transfer." + std::string(action) + " requires 'transfer_id'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                ActionOutcome outcome;
                if (action == "pause") outcome = m_host.PauseTransfer(tid);
                else if (action == "resume") outcome = m_host.ResumeTransfer(tid);
                else if (action == "cancel") outcome = m_host.CancelTransfer(tid);
                else if (action == "dismiss") outcome = m_host.DismissTransfer(tid);
                else outcome = m_host.RevealTransfer(tid);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrTargetResolution, "NOT_FOUND",
                        "transfer." + std::string(action) + " failed"));
                    return Value(nullptr);
                }
                if (action != "reveal")
                {
                    EmitEvent("transfer", "transfer.state_changed", false,
                        Object{ { "transfer_id", Value(tid) }, { "action", Value(std::string(action)) } });
                }
            }
            Object res;
            res["transfer_id"] = Value(tid);
            res["action"] = Value("transfer." + std::string(action));
            res["ok"] = Value(true);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        outErr = RpcError::Make(kErrMethodNotFound, "METHOD_NOT_FOUND",
            "Unknown transfer method: transfer." + std::string(action));
        return Value(nullptr);
    }

    Value ControlRpcDispatcher::SerializeAudioSnapshot(AudioStatusInfo const& a)
    {
        Object out;
        Array hosts;
        for (auto const& h : a.hosts)
        {
            Object ho;
            ho["id"] = Value(h.id.empty() ? ("audio:host:" + h.hostId) : h.id);
            ho["name"] = Value(h.name);
            ho["icon"] = Value(HostIndexFromOs(h.osLabel) == 1u ? "mac" : "win");
            ho["volume"] = Value(std::clamp(h.volume, 0, 100));
            ho["muted"] = Value(h.muted);
            ho["route_bits"] = Value(0);
            ho["routed_host_ids"] = Value(Array{});
            ho["active"] = Value(h.online);
            ho["effective_host_indices"] = Value(Array{});
            ho["hint"] = Value(h.shortName);
            ho["local"] = Value(h.local);
            ho["host_index"] = Value(static_cast<int64_t>(HostIndexFromOs(h.osLabel)));
            ho["acoustic_offset_ms"] = Value(0.0);
            hosts.push_back(Value(std::move(ho)));
        }
        out["hosts"] = Value(std::move(hosts));

        Array outputs;
        for (auto const& o : a.outputs)
        {
            Object oo;
            oo["id"] = Value(o.id.empty() ? ("audio:" + o.globalId) : o.id);
            oo["name"] = Value(o.name);
            oo["icon"] = Value(o.kind);
            oo["volume"] = Value(std::clamp(o.volume, 0, 100));
            oo["muted"] = Value(o.muted);
            uint32_t routeBits = 0u;
            Array routedIds;
            Array effIdx;
            for (auto const& rh : o.routedHostIds)
            {
                std::string const normRh = EnsureHostIdPrefix(rh);
                routedIds.push_back(Value(normRh));
                for (auto const& h : a.hosts)
                {
                    if (EnsureHostIdPrefix(h.hostId) == normRh)
                    {
                        uint8_t const idx = HostIndexFromOs(h.osLabel);
                        if ((routeBits & (1u << idx)) == 0u)
                        {
                            routeBits |= (1u << idx);
                            effIdx.push_back(Value(static_cast<int64_t>(idx)));
                        }
                        break;
                    }
                }
            }
            oo["route_bits"] = Value(static_cast<int64_t>(routeBits));
            oo["routed_host_ids"] = Value(std::move(routedIds));
            oo["active"] = Value(o.online && !o.suspendedByDisconnect);
            oo["effective_host_indices"] = Value(std::move(effIdx));
            oo["hint"] = Value(o.hostShortName);
            oo["local"] = Value(o.local);
            oo["acoustic_offset_ms"] = Value(o.acousticOffsetMs.value_or(0.0));
            outputs.push_back(Value(std::move(oo)));
        }
        out["outputs"] = Value(std::move(outputs));

        Array inputs;
        for (auto const& m : a.mics)
        {
            Object mo;
            mo["id"] = Value(m.id.empty() ? ("audio:" + m.globalId) : m.id);
            mo["name"] = Value(m.name);
            mo["icon"] = Value("mic");
            mo["volume"] = Value(std::clamp(m.volume, 0, 100));
            mo["muted"] = Value(m.muted);
            mo["route_bits"] = Value(0);
            mo["routed_host_ids"] = Value(Array{});
            mo["active"] = Value(m.active);
            mo["effective_host_indices"] = Value(Array{});
            mo["hint"] = Value(m.hostShortName);
            mo["acoustic_offset_ms"] = Value(0.0);
            inputs.push_back(Value(std::move(mo)));
        }
        out["inputs"] = Value(std::move(inputs));

        Object master;
        master["id"] = Value("audio:master");
        master["name"] = Value(a.masterTitle.empty() ? "主音量" : a.masterTitle);
        master["icon"] = Value("speaker");
        master["volume"] = Value(static_cast<int64_t>(std::min<uint32_t>(a.masterVolume, 100u)));
        master["muted"] = Value(a.masterMuted);
        master["route_bits"] = Value(0);
        master["routed_host_ids"] = Value(Array{});
        master["active"] = Value(true);
        master["effective_host_indices"] = Value(Array{});
        master["hint"] = Value("");
        master["acoustic_offset_ms"] = Value(0.0);
        out["master"] = Value(std::move(master));

        out["router_view_mode"] = Value(a.viewMode);
        out["show_in_panel"] = Value(a.showInPanel);
        out["auto_speaker_aec"] = Value(a.autoSpeakerAec);
        out["processing"] = Value(a.aecCurrentlyActive);
        out["capture_volume_keys"] = Value(a.captureVolumeKeys);
        out["volume_routing_mode"] = Value(a.routingMode);
        out["volume_key_target"] = Value("cursor");
        out["tap_active"] = Value(a.volumeHookRunning);
        out["bridge_status"] = Value(a.sync.mode);
        if (!a.focusedOutputId.empty())
        {
            out["focused_output_id"] = Value(
                a.focusedOutputId.rfind("audio:", 0) == 0 ? a.focusedOutputId : ("audio:" + a.focusedOutputId));
        }
        out["mic_level"] = Value(std::clamp(static_cast<double>(a.activeMicLevelPermille) / 1000.0, 0.0, 1.0));
        out["mic_hint"] = Value(a.micHint);

        Object syncObj;
        syncObj["backend"] = Value(a.sync.backend);
        syncObj["mode"] = Value(a.sync.mode);
        syncObj["codec"] = Value(a.sync.codec);
        syncObj["secure"] = Value(a.sync.secure);
        syncObj["clock_synced"] = Value(a.sync.clockSynced);
        syncObj["clock_offset_us"] = Value(a.sync.clockOffsetUs);
        syncObj["sync_error_us"] = Value(a.sync.syncErrorUs);
        syncObj["calibration"] = Value(a.sync.calibrationStatus);
        syncObj["hint"] = Value(a.sync.hint);
        out["sync"] = Value(std::move(syncObj));
        return Value(std::move(out));
    }

    Value ControlRpcDispatcher::HandleAudioMethod(
        std::string_view action,
        Object const& params,
        std::optional<RpcError>& outErr)
    {
        bool const dryRun = GetOptionalBoolParam(params, "dry_run").value_or(false);

        if (action == "status")
        {
            return SerializeAudioSnapshot(m_host.GetAudioStatus());
        }
        if (action == "rescan")
        {
            if (!dryRun)
            {
                auto outcome = m_host.RescanAudioDevices();
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "audio.rescan failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["rescanned"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "calibrate")
        {
            auto epOpt = GetOptionalStringParam(params, "endpoint_id");
            if (!dryRun)
            {
                auto outcome = m_host.CalibrateAudioEndpoint(
                    epOpt ? std::optional<std::string_view>(*epOpt) : std::nullopt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "audio.calibrate failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["calibrating"] = Value(!dryRun);
            if (epOpt) res["endpoint_id"] = Value(*epOpt);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "disconnect_output")
        {
            auto epOpt = GetOptionalStringParam(params, "endpoint_id");
            if (!epOpt || TrimUtf8(*epOpt).empty())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "audio.disconnect_output requires 'endpoint_id'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.DisconnectAudioOutput(TrimUtf8(*epOpt));
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "audio.disconnect_output failed"));
                    return Value(nullptr);
                }
                EmitEvent("audio", "audio.route_changed", false, Object{ { "endpoint_id", Value(TrimUtf8(*epOpt)) } });
            }
            Object res;
            res["disconnected"] = Value(!dryRun);
            res["endpoint_id"] = Value(TrimUtf8(*epOpt));
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "set_route")
        {
            auto srcOpt = GetOptionalStringParam(params, "source_id");
            auto dstOpt = GetOptionalStringParam(params, "target_id");
            auto enabledOpt = GetOptionalBoolParam(params, "enabled");
            if (!srcOpt || !dstOpt || !enabledOpt.has_value())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "audio.set_route requires 'source_id', 'target_id', and boolean 'enabled'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.SetAudioRoute(TrimUtf8(*srcOpt), TrimUtf8(*dstOpt), *enabledOpt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "audio.set_route failed"));
                    return Value(nullptr);
                }
                EmitEvent("audio", "audio.route_changed", false,
                    Object{ { "source_id", Value(TrimUtf8(*srcOpt)) }, { "target_id", Value(TrimUtf8(*dstOpt)) }, { "enabled", Value(*enabledOpt) } });
            }
            Object res;
            res["source_id"] = Value(TrimUtf8(*srcOpt));
            res["target_id"] = Value(TrimUtf8(*dstOpt));
            res["enabled"] = Value(*enabledOpt);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "set_volume")
        {
            auto targetOpt = GetOptionalStringParam(params, "target_id");
            auto volOpt = GetOptionalIntParam(params, "volume");
            if (!targetOpt || !volOpt.has_value() || *volOpt < 0 || *volOpt > 100)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "audio.set_volume requires 'target_id' and integer 'volume' in 0..100");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.SetAudioVolume(TrimUtf8(*targetOpt), static_cast<int>(*volOpt));
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "audio.set_volume failed"));
                    return Value(nullptr);
                }
                EmitEvent("audio", "audio.volume_changed", false,
                    Object{ { "target_id", Value(TrimUtf8(*targetOpt)) }, { "volume", Value(*volOpt) } });
            }
            Object res;
            res["target_id"] = Value(TrimUtf8(*targetOpt));
            res["volume"] = Value(*volOpt);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "set_mute")
        {
            auto targetOpt = GetOptionalStringParam(params, "target_id");
            auto mutedOpt = GetOptionalBoolParam(params, "muted");
            if (!targetOpt || !mutedOpt.has_value())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "audio.set_mute requires 'target_id' and boolean 'muted'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.SetAudioMute(TrimUtf8(*targetOpt), *mutedOpt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "audio.set_mute failed"));
                    return Value(nullptr);
                }
                EmitEvent("audio", "audio.mute_changed", false,
                    Object{ { "target_id", Value(TrimUtf8(*targetOpt)) }, { "muted", Value(*mutedOpt) } });
            }
            Object res;
            res["target_id"] = Value(TrimUtf8(*targetOpt));
            res["muted"] = Value(*mutedOpt);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "set_focus")
        {
            auto targetOpt = GetOptionalStringParam(params, "target_id");
            if (!targetOpt || TrimUtf8(*targetOpt).empty())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "audio.set_focus requires 'target_id'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.SetAudioFocus(TrimUtf8(*targetOpt));
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "audio.set_focus failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["target_id"] = Value(TrimUtf8(*targetOpt));
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "set_options")
        {
            AudioOptionsUpdate opts{};
            opts.aec = GetOptionalBoolParam(params, "aec");
            opts.captureKeys = GetOptionalBoolParam(params, "capture_keys");
            opts.routingMode = GetOptionalStringParam(params, "routing_mode");
            opts.viewMode = GetOptionalStringParam(params, "view_mode");
            opts.showInPanel = GetOptionalBoolParam(params, "show_in_panel");
            opts.routerExpanded = GetOptionalBoolParam(params, "router_expanded");
            opts.micExpanded = GetOptionalBoolParam(params, "mic_expanded");
            opts.expandedColumn = GetOptionalStringParam(params, "expanded_column");
            opts.endpointId = GetOptionalStringParam(params, "endpoint_id");
            opts.offsetMs = GetOptionalDoubleParam(params, "offset_ms");

            if (opts.routingMode && *opts.routingMode != "follow_active_output" && *opts.routingMode != "always_cursor_monitor")
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid routing_mode");
                return Value(nullptr);
            }
            if (opts.viewMode && *opts.viewMode != "tape" && *opts.viewMode != "matrix" && *opts.viewMode != "dial")
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid view_mode");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.SetAudioOptions(opts);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "audio.set_options failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["updated"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        outErr = RpcError::Make(kErrMethodNotFound, "METHOD_NOT_FOUND",
            "Unknown audio method: audio." + std::string(action));
        return Value(nullptr);
    }

    Value ControlRpcDispatcher::SerializeHotkeysSnapshot(HotkeyListInfo const& hk, AudioStatusInfo const& a)
    {
        Object out;
        out["capture_brightness_keys"] = Value(hk.captureBrightnessKeys);
        out["brightness_key_target"] = Value(hk.brightnessTarget);
        out["capture_volume_keys"] = Value(a.captureVolumeKeys);
        out["volume_key_target"] = Value(hk.volumeTarget);
        out["input_switch_target"] = Value(hk.inputSwitchTarget);
        Array slots;
        for (auto const& s : hk.slots)
        {
            Object so;
            so["slot"] = Value(s.slot);
            so["combo"] = Value(s.combo);
            std::string defCombo;
            if (s.slot == "kvm_toggle") defCombo = "Ctrl+Alt+K";
            else if (s.slot == "brightness_up") defCombo = "F15";
            else if (s.slot == "brightness_down") defCombo = "F14";
            so["default_combo"] = Value(defCombo);
            if (!s.target.empty()) so["target"] = Value(s.target);
            so["recording"] = Value(false);
            slots.push_back(Value(std::move(so)));
        }
        out["slots"] = Value(std::move(slots));
        return Value(std::move(out));
    }

    Value ControlRpcDispatcher::HandleHotkeyMethod(
        std::string_view action,
        Object const& params,
        std::optional<RpcError>& outErr)
    {
        bool const dryRun = GetOptionalBoolParam(params, "dry_run").value_or(false);

        if (action == "list")
        {
            return SerializeHotkeysSnapshot(m_host.GetHotkeys(), m_host.GetAudioStatus());
        }
        if (action == "set")
        {
            auto slotOpt = GetOptionalStringParam(params, "slot");
            auto comboOpt = GetOptionalStringParam(params, "combo");
            auto targetOpt = GetOptionalStringParam(params, "target");
            if (!slotOpt || TrimUtf8(*slotOpt).empty() || (!comboOpt && !targetOpt))
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "hotkey.set requires 'slot' and at least one of 'combo' or 'target'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.SetHotkey(
                    TrimUtf8(*slotOpt),
                    comboOpt ? std::optional<std::string_view>(*comboOpt) : std::nullopt,
                    targetOpt ? std::optional<std::string_view>(*targetOpt) : std::nullopt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "hotkey.set failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["slot"] = Value(TrimUtf8(*slotOpt));
            if (comboOpt) res["combo"] = Value(*comboOpt);
            if (targetOpt) res["target"] = Value(*targetOpt);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "clear")
        {
            auto slotOpt = GetOptionalStringParam(params, "slot");
            if (!slotOpt || TrimUtf8(*slotOpt).empty())
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "hotkey.clear requires 'slot'");
                return Value(nullptr);
            }
            if (!dryRun)
            {
                auto outcome = m_host.ClearHotkey(TrimUtf8(*slotOpt));
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "hotkey.clear failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["cleared"] = Value(!dryRun);
            res["slot"] = Value(TrimUtf8(*slotOpt));
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "reset")
        {
            auto slotOpt = GetOptionalStringParam(params, "slot");
            if (!dryRun)
            {
                auto outcome = m_host.ResetHotkeys(
                    slotOpt ? std::optional<std::string_view>(*slotOpt) : std::nullopt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "hotkey.reset failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["reset"] = Value(!dryRun);
            if (slotOpt) res["slot"] = Value(*slotOpt);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        outErr = RpcError::Make(kErrMethodNotFound, "METHOD_NOT_FOUND",
            "Unknown hotkey method: hotkey." + std::string(action));
        return Value(nullptr);
    }

    Value ControlRpcDispatcher::SerializeDiagSnapshot(DiagReportInfo const& d)
    {
        Object out;
        out["debug_logging"] = Value(d.debugLogging);
        out["log_directory"] = Value(d.logDirectory);
        Object eng;
        eng["abi_version"] = Value(FormatCoreAbiVersionString(d.coreAbiVersion));
        eng["audio_backend"] = Value(d.audioRustV3 ? "rustSyncV3" : "legacy");
        eng["kvm_backend"] = Value(d.kvmRustV3 ? "rustCoreV3" : "legacy");
        eng["transfer_backend"] = Value(d.transferRustV3 ? "rustCoreV3" : "legacy");
        eng["transfer_protocol"] = Value(d.transferProtocolV3 ? "v3-blake3-lz4" : "v2-legacy");
        eng["kvm_polling_hz"] = Value(static_cast<int64_t>(d.kvmPollingHz));
        eng["peer_rtt_us"] = Value(d.peerRttUs);
        out["engine"] = Value(std::move(eng));
        return Value(std::move(out));
    }

    Value ControlRpcDispatcher::HandleDiagMethod(
        std::string_view action,
        Object const& params,
        std::optional<RpcError>& outErr)
    {
        bool const dryRun = GetOptionalBoolParam(params, "dry_run").value_or(false);

        if (action == "report")
        {
            bool const includeCompat = GetOptionalBoolParam(params, "include_display_compat").value_or(false);
            auto const r = m_host.BuildDiagReport(includeCompat);
            Value base = SerializeDiagSnapshot(r);
            Object res = *base.AsObject();
            res["markdown"] = Value(r.markdown);
            res["total_log_bytes"] = Value(r.totalLogBytes);
            return Value(std::move(res));
        }
        if (action == "export")
        {
            auto outPath = GetOptionalStringParam(params, "output_path");
            bool const includeCompat = GetOptionalBoolParam(params, "include_display_compat").value_or(false);
            if (dryRun)
            {
                Object res;
                res["dry_run"] = Value(true);
                res["exported"] = Value(false);
                if (outPath) res["output_path"] = Value(*outPath);
                return Value(std::move(res));
            }
            auto outcome = m_host.ExportDiagReport(
                outPath ? std::optional<std::string_view>(*outPath) : std::nullopt,
                includeCompat);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "diag.export failed"));
                return Value(nullptr);
            }
            return Value(outcome.data.value_or(Object{ { "exported", Value(true) } }));
        }
        if (action == "clear_logs")
        {
            if (!dryRun)
            {
                auto outcome = m_host.ClearDiagLogs();
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "diag.clear_logs failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["cleared"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "open_logs")
        {
            if (dryRun)
            {
                Object res;
                res["dry_run"] = Value(true);
                res["opened"] = Value(false);
                return Value(std::move(res));
            }
            auto outcome = m_host.OpenDiagLogs();
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrGuiNotConnected, "GUI_NOT_CONNECTED", "diag.open_logs failed"));
                return Value(nullptr);
            }
            Object res = outcome.data.value_or(Object{});
            res["opened"] = Value(true);
            return Value(std::move(res));
        }

        outErr = RpcError::Make(kErrMethodNotFound, "METHOD_NOT_FOUND",
            "Unknown diag method: diag." + std::string(action));
        return Value(nullptr);
    }

    Value ControlRpcDispatcher::SerializeUpdaterSnapshot(UpdateStatusInfo const& u)
    {
        Object out;
        out["current_version"] = Value(u.currentVersion);
        // Map legacy "failed" -> canonical "error" (snapshot.rs:1174)
        std::string const stateStr = (u.phase == "failed") ? "error" : u.phase;
        out["state"] = Value(stateStr.empty() ? "idle" : stateStr);
        if (!u.availableVersion.empty()) out["available_version"] = Value(u.availableVersion);
        out["summary"] = Value("");
        out["action_label"] = Value(stateStr == "available" ? "安装更新" : "检查更新");
        out["size_text"] = Value("");
        out["feedback"] = Value(u.errorMessage);
        if (stateStr == "downloading" || stateStr == "verifying")
        {
            int const pct = static_cast<int>(std::llround(std::clamp(u.progress, 0.0, 1.0) * 100.0));
            out["progress_percent"] = Value(std::clamp(pct, 0, 100));
        }
        out["cert_change_detected"] = Value(false);
        return Value(std::move(out));
    }

    Value ControlRpcDispatcher::HandleUpdateMethod(
        std::string_view action,
        Object const& params,
        std::optional<RpcError>& outErr)
    {
        bool const dryRun = GetOptionalBoolParam(params, "dry_run").value_or(false);

        if (action == "status")
        {
            return SerializeUpdaterSnapshot(m_host.GetUpdateStatus());
        }
        if (action == "check")
        {
            if (!dryRun)
            {
                auto outcome = m_host.CheckForUpdates();
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "update.check failed"));
                    return Value(nullptr);
                }
            }
            return SerializeUpdaterSnapshot(m_host.GetUpdateStatus());
        }
        if (action == "install")
        {
            bool const allowCertChange = GetOptionalBoolParam(params, "allow_cert_change").value_or(false);
            if (!dryRun)
            {
                auto outcome = m_host.InstallUpdate(allowCertChange);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrConflict, "CONFLICT", "update.install failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["installing"] = Value(!dryRun);
            res["allow_cert_change"] = Value(allowCertChange);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "cancel")
        {
            if (!dryRun)
            {
                auto outcome = m_host.CancelUpdate();
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "update.cancel failed"));
                    return Value(nullptr);
                }
            }
            Object res;
            res["cancelled"] = Value(!dryRun);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }

        outErr = RpcError::Make(kErrMethodNotFound, "METHOD_NOT_FOUND",
            "Unknown update method: update." + std::string(action));
        return Value(nullptr);
    }

    Value ControlRpcDispatcher::SerializeAgentSnapshot(AgentStatusInfo const& ag)
    {
        Object out;
        std::string auth = ag.authLevel;
        if (auth == "observe") auth = "observe_only";
        if (auth.empty()) auth = "off";
        out["auth_level"] = Value(auth);
        out["session_state"] = Value(ag.sessionState.empty() ? "idle" : ag.sessionState);
        if (ag.leaseId != 0u) out["lease_id"] = Value(std::to_string(ag.leaseId));
        out["ttl_remaining_ms"] = Value(ag.ttlRemainingMs);
        if (!ag.sensitiveBoundary.empty() && ag.sensitiveBoundary != "none")
        {
            out["sensitive_boundary"] = Value(ag.sensitiveBoundary);
        }
        out["audit_entries"] = Value(static_cast<uint64_t>(ag.actionCount));
        out["audit_tail_seq"] = Value(static_cast<uint64_t>(ag.actionCount));
        return Value(std::move(out));
    }

    Value ControlRpcDispatcher::HandleAgentMethod(
        std::string_view action,
        Object const& params,
        RequestContext const& /*ctx*/,
        std::optional<RpcError>& outErr)
    {
        bool const dryRun = GetOptionalBoolParam(params, "dry_run").value_or(false);

        if (action == "status")
        {
            return SerializeAgentSnapshot(m_host.GetAgentStatus());
        }
        if (action == "set_off" || action == "pause" || action == "revoke")
        {
            auto reason = GetOptionalStringParam(params, "reason");
            if (!dryRun)
            {
                ActionOutcome outcome = (action == "set_off")
                    ? m_host.SetAgentOff(reason ? std::optional<std::string_view>(*reason) : std::nullopt)
                    : (action == "pause")
                        ? m_host.PauseAgent(reason ? std::optional<std::string_view>(*reason) : std::nullopt)
                        : m_host.RevokeAgent(reason ? std::optional<std::string_view>(*reason) : std::nullopt);
                if (!outcome.ok)
                {
                    outErr = outcome.error.value_or(RpcError::Make(kErrInternalError, "INTERNAL_ERROR",
                        "agent." + std::string(action) + " failed"));
                    return Value(nullptr);
                }
                EmitEvent("agent", "agent.state_changed", false, Object{ { "action", Value(std::string(action)) } });
            }
            Object res;
            res["action"] = Value("agent." + std::string(action));
            res["ok"] = Value(true);
            res["dry_run"] = Value(dryRun);
            return Value(std::move(res));
        }
        if (action == "request_elevation")
        {
            // STRICT Spec §4.2: NEVER synthesize USER_CONFIRMED or elevate via RPC/CLI!
            auto targetLevel = GetOptionalStringParam(params, "target_level");
            if (!targetLevel)
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "agent.request_elevation requires 'target_level' ('observe_only'|'interactive')");
                return Value(nullptr);
            }
            std::string const lvl = ToLowerAscii(TrimUtf8(*targetLevel));
            if (lvl != "observe" && lvl != "observe_only" && lvl != "interactive")
            {
                outErr = RpcError::Make(kErrInvalidParams, "INVALID_PARAMS",
                    "target_level must be 'observe', 'observe_only', or 'interactive'");
                return Value(nullptr);
            }
            auto outcome = m_host.RequestAgentElevation(lvl, /*resumeOnly=*/false);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(
                    kErrPermissionDenied, "HUMAN_CONFIRM_REQUIRED",
                    "Agent elevation requires out-of-band human confirmation"));
                return Value(nullptr);
            }
            // Fail-closed guard: even if a buggy host returned ok, NEVER claim direct elevation granted.
            outErr = RpcError::Make(
                kErrPermissionDenied, "HUMAN_CONFIRM_REQUIRED",
                "Agent elevation requires out-of-band physical human confirmation");
            return Value(nullptr);
        }
        if (action == "request_resume")
        {
            // STRICT Spec §4.2: NEVER synthesize USER_CONFIRMED or resume via RPC/CLI!
            auto outcome = m_host.RequestAgentElevation("", /*resumeOnly=*/true);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(
                    kErrPermissionDenied, "HUMAN_CONFIRM_REQUIRED",
                    "Agent resume requires out-of-band human confirmation"));
                return Value(nullptr);
            }
            outErr = RpcError::Make(
                kErrPermissionDenied, "HUMAN_CONFIRM_REQUIRED",
                "Agent resume requires out-of-band physical human confirmation");
            return Value(nullptr);
        }
        if (action == "audit_export")
        {
            auto outPath = GetOptionalStringParam(params, "output_path");
            if (dryRun)
            {
                Object res;
                res["dry_run"] = Value(true);
                if (outPath) res["output_path"] = Value(*outPath);
                return Value(std::move(res));
            }
            auto outcome = m_host.ExportAgentAudit(
                outPath ? std::optional<std::string_view>(*outPath) : std::nullopt);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrEngineUnavailable, "IPC_UNAVAILABLE", "agent.audit_export failed"));
                return Value(nullptr);
            }
            return Value(outcome.data.value_or(Object{}));
        }
        if (action == "audit_verify")
        {
            auto jsonlOpt = GetOptionalStringParam(params, "jsonl");
            auto pathOpt = GetOptionalStringParam(params, "path");
            if (!pathOpt) pathOpt = GetOptionalStringParam(params, "input_path");
            auto outcome = m_host.VerifyAgentAudit(
                jsonlOpt ? std::optional<std::string_view>(*jsonlOpt) : std::nullopt,
                pathOpt ? std::optional<std::string_view>(*pathOpt) : std::nullopt);
            if (!outcome.ok)
            {
                outErr = outcome.error.value_or(RpcError::Make(kErrEngineUnavailable, "IPC_UNAVAILABLE", "agent.audit_verify failed"));
                return Value(nullptr);
            }
            return Value(outcome.data.value_or(Object{ { "valid", Value(false) } }));
        }

        outErr = RpcError::Make(kErrMethodNotFound, "METHOD_NOT_FOUND",
            "Unknown agent method: agent." + std::string(action));
        return Value(nullptr);
    }

    Value ControlRpcDispatcher::SerializePreferencesSnapshot(PreferencesInfo const& pref)
    {
        Object out;
        out["launch_at_login"] = Value(pref.launchAtLogin);
        out["launch_at_login_requires_approval"] = Value(pref.launchAtLoginRequiresApproval);
        out["login_error"] = Value(pref.loginError);
        out["startup_mode"] = Value(pref.startupMode);
        out["show_dock_icon"] = Value(pref.showDockIcon);
        out["theme"] = Value(pref.theme);
        out["appearance"] = Value(pref.appearance);
        out["emboss_depth"] = Value(static_cast<int64_t>(std::min<uint8_t>(pref.embossDepth, 100u)));
        out["show_hud"] = Value(pref.showHud);
        out["show_monitor_volume_osd"] = Value(pref.showMonitorVolumeOsd);
        out["notify_files"] = Value(pref.notifyFiles);
        out["notify_devices"] = Value(pref.notifyDevices);
        out["debug_logging"] = Value(pref.debugLogging);
        out["capture_brightness_keys"] = Value(pref.captureBrightnessKeys);
        out["brightness_up_key"] = Value(pref.brightnessUpKey);
        out["brightness_down_key"] = Value(pref.brightnessDownKey);
        Array targets;
        for (auto const& t : pref.brightnessTargets)
        {
            Object to;
            to["id"] = Value(t.id);
            to["label"] = Value(t.label);
            targets.push_back(Value(std::move(to)));
        }
        out["brightness_targets"] = Value(std::move(targets));
        out["selected_brightness_target_id"] = Value(pref.selectedBrightnessTargetId);

        Object panel;
        panel["show_display_card"] = Value(pref.panelShowDisplayCard);
        panel["show_picture_controls"] = Value(pref.panelShowPictureControls);
        panel["show_display_power"] = Value(pref.panelShowDisplayPower);
        panel["show_topology_rebuild"] = Value(pref.panelShowTopologyRebuild);
        panel["show_audio_mixer"] = Value(pref.panelShowAudioMixer);
        out["panel"] = Value(std::move(panel));

        if (pref.hudLevel.has_value())
        {
            Object h;
            h["label"] = Value(pref.hudLevel->label);
            h["value"] = Value(static_cast<int64_t>(std::min<uint32_t>(pref.hudLevel->value, 100u)));
            h["is_volume"] = Value(pref.hudLevel->isVolume);
            h["muted"] = Value(pref.hudLevel->muted);
            if (!pref.hudLevel->detail.empty()) h["detail"] = Value(pref.hudLevel->detail);
            out["hud_level"] = Value(std::move(h));
        }
        if (pref.banner.has_value())
        {
            Object b;
            b["kind"] = Value(static_cast<int64_t>(pref.banner->kind));
            b["title"] = Value(pref.banner->title);
            b["detail"] = Value(pref.banner->detail);
            b["page"] = Value(static_cast<int64_t>(pref.banner->page));
            if (!pref.banner->displayId.empty()) b["display_id"] = Value(pref.banner->displayId);
            out["banner"] = Value(std::move(b));
        }
        return Value(std::move(out));
    }

    Value ControlRpcDispatcher::HandleStateSnapshot(
        Object const& params,
        RequestContext const& ctx,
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

        auto const daemonSt = m_host.GetDaemonStatus();
        auto const prefInfo = m_host.GetPreferencesInfo();
        auto const audioSt = m_host.GetAudioStatus();
        auto const diagSt = m_host.BuildDiagReport(false);

        Object snap;
        snap["schema_version"] = Value(1);
        snap["host_id"] = Value(EnsureHostIdPrefix(daemonSt.hostId));
        snap["platform"] = Value("windows");
        snap["seq"] = Value(m_eventSeq.load(std::memory_order_relaxed));
        snap["structural_rev"] = Value(m_snapshotRevision.load(std::memory_order_relaxed));
        snap["ts_utc_ms"] = Value(static_cast<int64_t>(CurrentUtcMs()));

        if (want("daemon"))
        {
            snap["daemon"] = SerializeDaemonStatus(daemonSt);
        }
        if (want("ui"))
        {
            snap["ui"] = SerializeUiStatus(m_host.GetUiStatus());
        }
        if (want("display") || want("displays"))
        {
            auto const displays = m_host.ListDisplays();
            Array arr;
            arr.reserve(displays.size());
            for (auto const& d : displays) arr.push_back(SerializeDisplay(d));
            snap["displays"] = Value(std::move(arr));
            snap["displays_overflow"] = Value(false);
            std::string const selId = m_host.SelectedDisplayId();
            if (!selId.empty()) snap["selected_display_id"] = Value(selId);
            snap["sync_input_switch"] = Value(prefInfo.syncInputSwitch);
            snap["hardware"] = SerializeHardwareHandoff(m_host.GetDisplayHandoffState());
        }
        if (want("layout"))
        {
            snap["layout"] = SerializeLayoutSnapshot(m_host.GetLayoutState());
        }
        if (want("topology"))
        {
            snap["topology"] = SerializeTopologySnapshot(m_host.GetTopologyState());
        }
        if (want("peer"))
        {
            snap["peer"] = SerializePeerSnapshot(m_host.GetPeerStatus());
        }
        if (want("kvm"))
        {
            snap["kvm"] = SerializeKvmSnapshot(m_host.GetKvmStatus());
        }
        if (want("clipboard"))
        {
            bool const includeHistory = (ctx.channel != ChannelKind::Agent && ctx.effectiveActor != ActorKind::AiAgent);
            auto const clipSt = m_host.GetClipboardStatus();
            auto const history = includeHistory
                ? m_host.GetClipboardHistory(EngineHistory::kMaxClipboardHistory)
                : std::vector<EngineHistory::ClipboardEntry>{};
            snap["clipboard"] = SerializeClipboardSnapshot(clipSt, history, includeHistory);
        }
        if (want("transfer"))
        {
            auto const clipSt = m_host.GetClipboardStatus();
            auto const transfers = m_host.ListTransfers(/*includeFinished=*/true);
            snap["transfer"] = SerializeTransferSnapshot(
                transfers, clipSt.defaultPasteDirectory, diagSt.transferProtocolV3);
        }
        if (want("audio"))
        {
            snap["audio"] = SerializeAudioSnapshot(audioSt);
        }
        if (want("hotkey") || want("hotkeys"))
        {
            snap["hotkeys"] = SerializeHotkeysSnapshot(m_host.GetHotkeys(), audioSt);
        }
        if (want("preferences") || want("config"))
        {
            snap["preferences"] = SerializePreferencesSnapshot(prefInfo);
        }
        if (want("permissions") || want("daemon"))
        {
            snap["permissions"] = SerializePermissionsSnapshot(m_host.GetPermissions(false), audioSt);
        }
        if (want("update") || want("updater"))
        {
            snap["updater"] = SerializeUpdaterSnapshot(m_host.GetUpdateStatus());
        }
        if (want("diag"))
        {
            snap["diag"] = SerializeDiagSnapshot(diagSt);
        }
        if (want("agent"))
        {
            snap["agent"] = SerializeAgentSnapshot(m_host.GetAgentStatus());
        }

        return Value(std::move(snap));
    }

    Value ControlRpcDispatcher::HandleEventsMethod(
        std::string_view action,
        Object const& params,
        RequestContext const& ctx,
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
                res["snapshot"] = HandleStateSnapshot(Object{}, ctx, outErr);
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

        outErr = RpcError::Make(kErrMethodNotFound, "METHOD_NOT_FOUND",
            "Unknown events method: events." + std::string(action));
        return Value(nullptr);
    }
} // namespace MiDisplay::ControlRpc
