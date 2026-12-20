#pragma once
#include "TrayProtocol.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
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
                            std::wstring_view mask, std::wstring_view theme,
                            std::wstring_view uiNew = L"")
        {
            if (!legacy.empty() && legacy != L"0") return {};
            bool const p1Enabled = (enable == L"1");
            bool const uiNewEnabled = (uiNew == L"1");
            if (!p1Enabled && !uiNewEnabled) return {};
            unsigned bits = 0;
            if (mask.empty())
            {
                // P4b default: M0 Shell (1) | M1 Display (2) | M2 Layout (4) | M3 Peer (8) | M4 Kvm (16) | M5 Clip/Files (32) = 63
                bits = uiNewEnabled ? 63u : 0u;
            }
            else
            {
                for (auto digit : mask)
                {
                    if (digit < L'0' || digit > L'9') { bits = 0; break; }
                    bits = bits * 10 + static_cast<unsigned>(digit - L'0');
                    if (bits > 255) { bits = 0; break; }
                }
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
        if (reply < static_cast<intptr_t>(Reply) || reply > static_cast<intptr_t>(Reply + 511)) return {};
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
                             read(L"MIDISPLAY_UI_BATCHES"), read(L"MIDISPLAY_UI_THEME"),
                             read(L"MIDISPLAY_UI_NEW"));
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

    inline int MinimumBrightness(std::wstring_view id)
    {
        return id.starts_with(L"builtin:") ? 0 : 1;
    }

    inline std::optional<int> NormalizeScreenBrightness(
        std::wstring_view id,
        bool online,
        bool sleeping,
        int rawBrightness,
        TrayProtocol::BacklightAvailability availability)
    {
        if (!online) return std::nullopt;
        if (sleeping) return 0;
        if (availability == TrayProtocol::BacklightAvailability::Unknown ||
            availability == TrayProtocol::BacklightAvailability::Unsupported)
        {
            return std::nullopt;
        }
        if (availability == TrayProtocol::BacklightAvailability::Unspecified &&
            !id.starts_with(L"builtin:") &&
            rawBrightness == 0)
        {
            return std::nullopt;
        }
        int const minimum = MinimumBrightness(id);
        if (rawBrightness < minimum || rawBrightness > 100) return std::nullopt;
        return rawBrightness;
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
                screen.brightness = NormalizeScreenBrightness(
                    id, online, screen.sleeping, source.backlight, source.backlightAvailability);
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
            if (builtin.online && source.builtinBrightnessSupported)
            {
                builtin.brightness = NormalizeScreenBrightness(
                    builtin.id.empty() ? std::wstring_view(L"builtin:") : std::wstring_view(builtin.id),
                    builtin.online,
                    false,
                    source.builtinBrightness,
                    TrayProtocol::BacklightAvailability::Known);
            }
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
        std::wstring object{}, anchor{};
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

    enum class Kind { Open, Back, Forward, Refresh, Brightness, SelectScreen };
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
        struct ObserverEntry
        {
            uint64_t token{};
            Callback callback;
        };
        uint64_t session_, received_{}, revision_{}, issued_{}, consumed_{};
        uint64_t nextToken_{};
        Summary summary_;
        Route current_;
        std::vector<Route> past_, future_;
        std::map<std::string, ObserverEntry> observers_;

        Route Normalize(Route route) const
        {
            if ((route.page == Page::Display || route.page == Page::Layout) &&
                !route.object.empty() && !summary_.Target(route.object))
                return Route{route.page};
            return route;
        }
    public:
        explicit Store(uint64_t session) : session_(session) {}
        Summary const& State() const { return summary_; }
        Route const& Current() const { return current_; }
        uint64_t Revision() const noexcept { return revision_; }

        std::optional<Route> PeekBackRaw() const
        {
            for (auto it = past_.rbegin(); it != past_.rend(); ++it)
            {
                if (static_cast<size_t>(it->page) >= Batches.size()) continue;
                if (Normalize(*it) != current_) return *it;
            }
            return std::nullopt;
        }

        std::optional<Route> PeekForwardRaw() const
        {
            for (auto it = future_.rbegin(); it != future_.rend(); ++it)
            {
                if (static_cast<size_t>(it->page) >= Batches.size()) continue;
                if (Normalize(*it) != current_) return *it;
            }
            return std::nullopt;
        }

        bool CanGoBack() const { return PeekBackRaw().has_value(); }
        bool CanGoForward() const { return PeekForwardRaw().has_value(); }

        void Observe(std::string const& key, Callback cb)
        {
            if (cb) observers_[key] = ObserverEntry{++nextToken_, std::move(cb)};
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
                std::vector<std::pair<std::string, uint64_t>> snapshotKeys;
                snapshotKeys.reserve(observers_.size());
                for (auto const& [key, entry] : observers_)
                    snapshotKeys.emplace_back(key, entry.token);
                std::sort(snapshotKeys.begin(), snapshotKeys.end(),
                    [](auto const& a, auto const& b) { return a.second < b.second; });
                auto snapshot = summary_;
                for (auto const& [key, token] : snapshotKeys)
                {
                    if (revision_ != version) break;
                    auto it = observers_.find(key);
                    if (it == observers_.end() || it->second.token != token) continue;
                    auto cb = it->second.callback;
                    cb(snapshot);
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
                    action.value < MinimumBrightness(target->id) || action.value > 100) return Result::Unavailable;
            }
            if (kind == Kind::SelectScreen)
            {
                auto target = summary_.Target(action.route.object);
                if (!target) return Result::Unavailable;
                return sink(action) ? Result::Accepted : Result::Unavailable;
            }
            if (kind == Kind::Refresh || kind == Kind::Brightness)
                return sink(action) ? Result::Accepted : Result::Unavailable;

            if (kind == Kind::Open)
            {
                if (static_cast<size_t>(action.route.page) >= Batches.size()) return Result::Unavailable;
                Route next = Normalize(action.route);
                auto past = past_;
                auto future = future_;
                Route current = current_;
                if (next != current)
                {
                    if (past.size() == 64) past.erase(past.begin());
                    past.push_back(current);
                    future.clear();
                    current = next;
                }
                if (!sink(Action{Kind::Open, next})) return Result::Unavailable;
                past_ = std::move(past);
                future_ = std::move(future);
                current_ = std::move(current);
                return Result::Accepted;
            }

            if (kind == Kind::Back)
            {
                auto past = past_;
                auto future = future_;
                std::optional<Route> found;
                while (!past.empty())
                {
                    auto candidate = std::move(past.back());
                    past.pop_back();
                    if (static_cast<size_t>(candidate.page) >= Batches.size()) continue;
                    auto resolved = Normalize(std::move(candidate));
                    if (resolved != current_)
                    {
                        found = std::move(resolved);
                        break;
                    }
                }
                if (!found) return Result::Unavailable;
                if (!sink(Action{Kind::Open, *found})) return Result::Unavailable;
                future.push_back(current_);
                past_ = std::move(past);
                future_ = std::move(future);
                current_ = std::move(*found);
                return Result::Accepted;
            }

            if (kind == Kind::Forward)
            {
                auto past = past_;
                auto future = future_;
                std::optional<Route> found;
                while (!future.empty())
                {
                    auto candidate = std::move(future.back());
                    future.pop_back();
                    if (static_cast<size_t>(candidate.page) >= Batches.size()) continue;
                    auto resolved = Normalize(std::move(candidate));
                    if (resolved != current_)
                    {
                        found = std::move(resolved);
                        break;
                    }
                }
                if (!found) return Result::Unavailable;
                if (!sink(Action{Kind::Open, *found})) return Result::Unavailable;
                if (past.size() == 64) past.erase(past.begin());
                past.push_back(current_);
                past_ = std::move(past);
                future_ = std::move(future);
                current_ = std::move(*found);
                return Result::Accepted;
            }

            return Result::Unavailable;
        }
    };
}
