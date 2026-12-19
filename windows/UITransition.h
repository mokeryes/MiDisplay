#pragma once
#include "TrayProtocol.h"
#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Single UI-thread owner. No XAML objects, device controllers or mutable business state.
namespace UITransition
{
    enum class Page { Home, Display, Layout, Peer, Kvm, Clip, Files, Audio, IO, Theme, Startup, Keys, Permissions, Updates, Logs };
    enum class Pane { Monitors, Synergy, Audio, General };

    inline constexpr std::array<unsigned, 15> Batches{ 0,1,2,3,4,5,5,6,6,0,7,7,7,7,7 };
    inline constexpr std::array<unsigned, 8> Required{ 1,3,7,11,31,43,75,223 };

    inline Pane Legacy(Page page)
    {
        switch (page)
        {
        case Page::Home: case Page::Display: case Page::Layout: return Pane::Monitors;
        case Page::Peer: case Page::Kvm: case Page::Clip: case Page::Files: return Pane::Synergy;
        case Page::Audio: case Page::IO: return Pane::Audio;
        default: return Pane::General;
        }
    }

    struct Policy
    {
        bool enabled{};
        unsigned batches{};
        bool candidate{};

        static Policy Parse(std::wstring_view enable, std::wstring_view legacy,
                            std::wstring_view mask, std::wstring_view theme)
        {
            if (enable != L"1" || (!legacy.empty() && legacy != L"0")) return {};
            unsigned bits = 0;
            for (auto digit : mask)
            {
                if (digit < L'0' || digit > L'9') { bits = 0; break; }
                bits = bits * 10 + (digit - L'0');
                if (bits > 255) { bits = 0; break; }
            }
            return {true, bits, theme == L"1"};
        }

        bool Permits(Page page, unsigned installed) const
        {
            auto index = static_cast<size_t>(page);
            if (!enabled || index >= Batches.size()) return false;
            auto required = Required[Batches[index]];
            return (batches & installed & required) == required;
        }
    };

    // Optional extension of Ready. 0 request and 1 reply retain their existing meaning.
    // No changes to fixed-size snapshots, command numbers or WM_COPYDATA payloads.
    inline constexpr uint32_t Hello = 0x4D440100;
    inline constexpr uint32_t Reply = 0x4D410000;
    inline uint32_t Negotiate(Policy policy, intptr_t hello)
    {
        if (!policy.enabled || hello != Hello) return 1;
        return Reply | (policy.batches & 255u) | (policy.candidate ? 256u : 0u);
    }
    inline Policy Decode(intptr_t reply)
    {
        if (reply < Reply || reply > Reply + 511) return {};
        return {true, static_cast<unsigned>(reply) & 255u, (reply & 256) != 0};
    }
#ifdef _WIN32
    inline Policy StartupPolicy()
    {
        auto read = [](wchar_t const* name) {
            wchar_t buffer[16]{};
            auto length = GetEnvironmentVariableW(name, buffer, 16);
            return std::wstring(length >= 16 ? L"invalid" : buffer);
        };
        return Policy::Parse(read(L"MIDISPLAY_UI_P1"), read(L"MIDISPLAY_LEGACY_UI"),
                             read(L"MIDISPLAY_UI_BATCHES"), read(L"MIDISPLAY_UI_THEME"));
    }
#endif

    struct Screen
    {
        std::wstring id, name;
        bool online{};
        std::optional<int> brightness;
        bool sleeping{};
        bool operator==(Screen const&) const = default;
    };
    struct Summary
    {
        std::vector<Screen> screens;
        std::wstring selected;
        bool connected{};
        int transfers{}, outputs{};
        bool operator==(Summary const&) const = default;

        Screen const* Target(std::wstring const& id) const
        {
            if (id.empty()) return nullptr;
            Screen const* found = nullptr;
            for (auto const& screen : screens)
            {
                if (screen.id != id) continue;
                if (found) return nullptr;
                found = &screen;
            }
            return found;
        }
    };

    template<size_t N>
    inline std::wstring Text(wchar_t const (&buffer)[N])
    {
        auto end = std::find(buffer, buffer + N, L'\0');
        return {buffer, end};
    }

    inline Summary Project(TrayProtocol::Snapshot const& source)
    {
        Summary result;
        int count = std::clamp(source.monitorCount, 0, TrayProtocol::MaxMonitors);
        for (int i = 0; i < count; ++i)
        {
            auto const& tab = source.monitors[i];
            std::wstring id;
            if (tab.backend == TrayProtocol::DisplayBackend::Smart)
            {
                auto end = std::find(std::begin(tab.id), std::end(tab.id), '\0');
                if (end != std::begin(tab.id) && end < std::end(tab.id) - 1)
                {
                    id = L"smart:";
                    for (auto p = tab.id; p != end; ++p) id.push_back(static_cast<unsigned char>(*p));
                }
            }
            else
            {
                auto key = Text(tab.stableKey);
                if (!key.empty() && key.size() < std::size(tab.stableKey) - 1) id = L"external:" + key;
            }
            bool online = tab.online && !tab.isAutoSoftDisconnected && !tab.isManualSoftDisconnected;
            Screen screen{id, Text(tab.name), online, {}};
            if (i == source.selectedMonitor)
            {
                result.selected = id;
                screen.sleeping = source.isScreenOff;
                if (online && source.backlight >= 0 && source.backlight <= 100)
                    screen.brightness = source.backlight;
            }
            result.screens.push_back(std::move(screen));
        }
        if (source.hasBuiltinDisplay)
        {
            Screen builtin{L"", Text(source.builtinDisplayName), true, {}};
            for (int i = 0; i < std::clamp(source.physicalDisplayCount, 0, TrayProtocol::MaxMonitors); ++i)
            {
                auto const& slot = source.physicalDisplays[i];
                if (!slot.isBuiltin) continue;
                auto key = Text(slot.stableKey);
                if (!key.empty() && key.size() < std::size(slot.stableKey) - 1) builtin.id = L"builtin:" + key;
                builtin.online = !slot.isSoftDisconnected;
                break;
            }
            if (builtin.online && source.builtinBrightnessSupported &&
                source.builtinBrightness >= 0 && source.builtinBrightness <= 100)
                builtin.brightness = source.builtinBrightness;
            if (count == 0) result.selected = builtin.id;
            result.screens.push_back(std::move(builtin));
        }
        if (!result.Target(result.selected)) result.selected.clear();
        result.connected = source.peerControlConnected;
        result.transfers = std::clamp(source.transferCount, 0, TrayProtocol::MaxTransferSlots);
        result.outputs = std::clamp(source.audioOutputCount, 0, TrayProtocol::MaxAudioOutputs);
        return result;
    }

    struct Route
    {
        Page page{Page::Home};
        std::wstring object, anchor;
        bool operator==(Route const&) const = default;
    };

    class Presenters
    {
        using Presenter = std::function<bool(Route const&)>;
        std::array<Presenter, 8> handlers_;
    public:
        void Register(unsigned batch, Presenter handler)
        {
            if (batch < handlers_.size()) handlers_[batch] = std::move(handler);
        }
        template<class Fallback>
        bool Present(Route const& route, Policy policy, Fallback&& fallback) const
        {
            unsigned installed = 0;
            for (unsigned i = 0; i < handlers_.size(); ++i)
                if (handlers_[i]) installed |= 1u << i;
            if (policy.Permits(route.page, installed))
                return handlers_[Batches[static_cast<size_t>(route.page)]](route);
            return fallback(Legacy(route.page));
        }
    };

    enum class Kind { Open, Back, Forward, Refresh, Brightness };
    struct Action
    {
        Kind kind{};
        Route route{};
        int value{};
    };
    struct Request
    {
        uint64_t session, sequence, revision;
        Action action;
    };
    enum class Result { Accepted, Stale, Unavailable };

    class Store
    {
        using Callback = std::function<void(Summary const&)>;
        uint64_t session_, received_{}, revision_{}, issued_{}, consumed_{};
        Summary summary_;
        Route current_;
        std::vector<Route> past_, future_;
        std::map<std::string, Callback> observers_;
    public:
        explicit Store(uint64_t session) : session_(session) {}
        Summary const& State() const { return summary_; }
        Route const& Current() const { return current_; }

        void Observe(std::string const& key, Callback cb)
        {
            if (cb) observers_[key] = std::move(cb);
            else observers_.erase(key);
        }

        bool Receive(Summary value, uint64_t session, uint64_t sequence)
        {
            if (session != session_ || sequence <= received_) return false;
            received_ = sequence;
            if (revision_ && value == summary_) return true;
            summary_ = std::move(value);
            auto version = ++revision_;
            if (!observers_.empty())
            {
                auto listeners = observers_;
                auto snapshot = summary_;
                for (auto const& [key, cb] : listeners)
                {
                    if (revision_ != version) break;
                    if (observers_.contains(key)) cb(snapshot);
                }
            }
            return true;
        }

        Request Issue(Action action) { return {session_, ++issued_, revision_, std::move(action)}; }

        template<class Sink>
        Result Dispatch(Request const& command, Sink&& sink)
        {
            if (command.session != session_ || command.sequence <= consumed_ || command.sequence > issued_)
                return Result::Stale;
            consumed_ = command.sequence;
            auto const& action = command.action;
            auto kind = action.kind;
            if (kind == Kind::Brightness)
            {
                if (command.revision != revision_) return Result::Stale;
                auto target = summary_.Target(action.route.object);
                if (!target || !target->online || target->sleeping || !target->brightness || summary_.selected != target->id ||
                    action.value < (target->id.starts_with(L"builtin:") ? 0 : 1) || action.value > 100) return Result::Unavailable;
            }
            if (kind == Kind::Refresh || kind == Kind::Brightness)
                return sink(action) ? Result::Accepted : Result::Unavailable;

            Route next;
            if (kind == Kind::Open) next = action.route;
            else if (kind == Kind::Back && !past_.empty()) next = past_.back();
            else if (kind == Kind::Forward && !future_.empty()) next = future_.back();
            else return Result::Unavailable;
            if (static_cast<size_t>(next.page) >= Batches.size()) return Result::Unavailable;
            if ((next.page == Page::Display || next.page == Page::Layout) &&
                !next.object.empty() && !summary_.Target(next.object)) next = Route{next.page};
            if (!sink(Action{Kind::Open, next})) return Result::Unavailable;
            if (next != current_)
            {
                if (kind == Kind::Back) { past_.pop_back(); future_.push_back(current_); }
                else
                {
                    if (past_.size() == 64) past_.erase(past_.begin());
                    past_.push_back(current_);
                    if (kind == Kind::Forward) future_.pop_back();
                    else future_.clear();
                }
                current_ = std::move(next);
            }
            return Result::Accepted;
        }
    };
}
