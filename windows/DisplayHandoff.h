#pragma once

// Control channel only. No ADB address, executable command or pairing material
// ever crosses the peer link. A key is an opaque handle for this session.
#include "PeerProtocol.h"

namespace DisplayHandoff
{
    inline constexpr size_t kMaxPayload = 16384;
    inline constexpr size_t kMaxPanels = 16;
    struct Panel
    {
        uint32_t key{};
        std::string name;
        uint32_t source{};
        std::vector<uint32_t> inputs;
        bool online{};
        std::string displayKey;
        uint32_t localSource{};
        bool operator==(Panel const&) const = default;

        // A delayed rebuild request must not outlive a source or binding
        // change. A shared display rename alone does not change the role.
        bool SameInputs(Panel const& other) const
        {
            return key == other.key && displayKey == other.displayKey && online == other.online
                && source == other.source && localSource == other.localSource && inputs == other.inputs;
        }
    };

    struct Frame
    {
        std::string kind, id;
        uint32_t key{}, source{}, hdmi{}, dp{}, external{};
        bool builtin{};
        std::vector<Panel> panels;
        std::string hdmiKey, dpKey;
        uint32_t holderKey{}, holderSource{};
        bool operator==(Frame const&) const = default;
    };

    inline bool ValidSource(uint32_t value)
    {
        return value == 23 || value == 24 || value == 29 || value == 30;
    }

    inline bool ValidId(std::string_view id)
    {
        return id.size() == 32 && id.find_first_not_of("0123456789abcdefABCDEF") == id.npos;
    }

    inline bool Terminal(std::string_view kind)
    {
        return kind == "done" || kind == "failed" || kind == "restored" || kind == "uncertain";
    }

    inline bool RebuildCommand(std::string_view kind)
    {
        return kind == "wake" || kind == "pulse" || kind == "release" || kind == "finish";
    }

    inline bool RebuildAck(std::string_view kind)
    {
        return kind == "held" || kind == "awake" || kind == "pulsed" || kind == "released";
    }

    inline bool ValidKey(std::string_view value)
    {
        return value.empty() || DisplayIdentify::ValidText(value, 512);
    }

    // Windows only consumes the request/observation subset. Decoding the other
    // direction here too lets the portable wire tests check both contracts.
    inline std::optional<Frame> Decode(std::string_view bytes)
    {
        using namespace PeerProtocol;
        if (bytes.empty() || bytes.size() > kMaxPayload) return std::nullopt;
        auto root = Json::Parser(bytes, true).Parse();
        if (!root || !root->IsObject()) return std::nullopt;
        auto const count = root->AsObject()->size();
        auto const* version = root->Get("v");
        auto const* kind = root->Get("kind");
        if (!version || !version->IsInt() || version->AsInt64() != 1 || !kind || !kind->IsString())
            return std::nullopt;
        auto number = [](Json::Value const* n, uint32_t& dest) {
            if (!n || !n->IsInt() || n->AsInt64() < 0 || n->AsInt64() > UINT32_MAX) return false;
            dest = static_cast<uint32_t>(n->AsInt64());
            return true;
        };
        auto text = [](Json::Value const* s, std::string& dest) {
            if (!s || !s->IsString()) return false;
            dest = s->AsString();
            return true;
        };
        Frame f;
        f.kind = kind->AsString();
        if (f.kind == "list" && count == 2) return f;
        if (f.kind == "catalog" && count == 3)
        {
            auto const* values = root->Get("panels");
            if (!values || !values->IsArray() || values->AsArray()->size() > kMaxPanels) return std::nullopt;
            std::unordered_set<uint32_t> seen;
            for (auto const& raw : *values->AsArray())
            {
                if (!raw.IsObject() || raw.AsObject()->size() != 7) return std::nullopt;
                Panel panel;
                auto const* online = raw.Get("online");
                auto const* inputs = raw.Get("inputs");
                if (!number(raw.Get("key"), panel.key) || !panel.key || !seen.insert(panel.key).second
                    || !text(raw.Get("name"), panel.name) || !DisplayIdentify::ValidText(panel.name, 1024)
                    || !text(raw.Get("displayKey"), panel.displayKey) || !ValidKey(panel.displayKey)
                    || !number(raw.Get("localSource"), panel.localSource) || (panel.localSource && !ValidSource(panel.localSource))
                    || !number(raw.Get("source"), panel.source) || (panel.source && !ValidSource(panel.source))
                    || !online || !online->IsBool() || !inputs || !inputs->IsArray()
                    || inputs->AsArray()->size() > 4) return std::nullopt;
                panel.online = online->AsBool(false);
                for (auto const& n : *inputs->AsArray())
                {
                    uint32_t source{};
                    if (!number(&n, source) || !ValidSource(source)
                        || std::find(panel.inputs.begin(), panel.inputs.end(), source) != panel.inputs.end())
                        return std::nullopt;
                    panel.inputs.push_back(source);
                }
                f.panels.push_back(std::move(panel));
            }
            return f;
        }
        if (!text(root->Get("id"), f.id) || !ValidId(f.id)) return std::nullopt;
        if (count == 3 && (Terminal(f.kind) || f.kind == "cancel"
            || RebuildCommand(f.kind) || RebuildAck(f.kind))) return f;
        if (count == 7 && f.kind == "rebuild"
            && number(root->Get("key"), f.key) && f.key
            && number(root->Get("holderKey"), f.holderKey) && f.holderKey && f.key != f.holderKey
            && number(root->Get("source"), f.source) && ValidSource(f.source)
            && number(root->Get("holderSource"), f.holderSource) && ValidSource(f.holderSource)
            && (f.source <= 24) != (f.holderSource <= 24)) return f;
        if (count == 5 && (f.kind == "request" || f.kind == "begin")
            && number(root->Get("key"), f.key) && f.key
            && number(root->Get("source"), f.source) && ValidSource(f.source)) return f;
        auto const* builtin = root->Get("builtin");
        if (count == 9 && f.kind == "state" && builtin && builtin->IsBool()
            && number(root->Get("hdmi"), f.hdmi) && number(root->Get("dp"), f.dp)
            && number(root->Get("external"), f.external) && f.external <= 32
            && f.hdmi <= f.external && f.dp <= f.external - f.hdmi
            && text(root->Get("hdmiKey"), f.hdmiKey) && ValidKey(f.hdmiKey)
            && text(root->Get("dpKey"), f.dpKey) && ValidKey(f.dpKey)
            && (f.hdmiKey.empty() || f.hdmi == 1) && (f.dpKey.empty() || f.dp == 1)
            && (f.dpKey.empty() || f.dpKey != f.hdmiKey))
        {
            f.builtin = builtin->AsBool(false);
            return f;
        }
        return std::nullopt;
    }

    inline std::optional<std::string> Encode(Frame const& f)
    {
        namespace J = PeerProtocol::Json;
        J::Object obj{{"v", 1}, {"kind", f.kind}};
        if (f.kind == "catalog")
        {
            J::Array panels;
            for (auto const& p : f.panels)
            {
                J::Array inputs;
                for (auto s : p.inputs) inputs.emplace_back(int64_t(s));
                panels.emplace_back(J::Object{{"key", int64_t(p.key)}, {"source", int64_t(p.source)},
                    {"localSource", int64_t(p.localSource)}, {"displayKey", p.displayKey},
                    {"name", p.name}, {"online", p.online}, {"inputs", std::move(inputs)}});
            }
            obj["panels"] = std::move(panels);
        }
        else if (f.kind != "list")
        {
            obj["id"] = f.id;
            if (f.kind == "request" || f.kind == "begin" || f.kind == "rebuild")
            {
                obj["key"] = int64_t(f.key);
                obj["source"] = int64_t(f.source);
                if (f.kind == "rebuild")
                {
                    obj["holderKey"] = int64_t(f.holderKey);
                    obj["holderSource"] = int64_t(f.holderSource);
                }
            }
            else if (f.kind == "state")
            {
                obj["hdmi"] = int64_t(f.hdmi);
                obj["dp"] = int64_t(f.dp);
                obj["external"] = int64_t(f.external);
                obj["builtin"] = f.builtin;
                obj["hdmiKey"] = f.hdmiKey;
                obj["dpKey"] = f.dpKey;
            }
        }
        auto bytes = J::Stringify(obj);
        if (!Decode(bytes)) return std::nullopt;
        return bytes;
    }
}
