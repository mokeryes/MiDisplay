#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include "../UITransition.h"
#include "../UIThemeRecord.h"
#include <cassert>
#include <fstream>
#include <iostream>
#include <memory>
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "windowsapp.lib")

using namespace UITransition;

void CheckPolicy()
{
    auto all = Policy::Parse(L"1", L"", L"255", L"1");
    auto rescue = Policy::Parse(L"1", L"1", L"255", L"1");
    assert(!Policy::Parse(L"", L"", L"255", L"1").enabled);
    assert(!rescue.enabled && !rescue.candidate);
    assert(Policy::Parse(L"1", L"", L"256", L"1").batches == 0);
    assert(Negotiate(all, 0) == 1 && Negotiate(rescue, Hello) == 1);
    assert(Negotiate(all, Hello + 1) == 1 && !Decode(1).enabled && !Decode(-1).enabled);
    auto negotiated = Decode(Negotiate(all, Hello));
    assert(negotiated.enabled && negotiated.batches == 255 && negotiated.candidate);

    std::ifstream routes("tests/ui-transition/routes.tsv");
    std::string page, pane;
    unsigned required, i = 0;
    const char* pages[] = {"home","display","layout","peer","kvm","clip","files","audio","io",
                           "theme","startup","keys","permissions","updates","logs"};
    const char* panes[] = {"monitors","synergy","audio","general"};
    while (routes >> page >> pane >> required)
    {
        assert(i < std::size(pages) && page == pages[i]);
        auto target = static_cast<Page>(i++);
        assert(pane == panes[static_cast<unsigned>(Legacy(target))]);
        for (unsigned mask = 0; mask < 256; ++mask)
        {
            assert(all.Permits(target, mask) == ((mask & required) == required));
            assert(!rescue.Permits(target, mask));
        }
    }
    assert(i == 15);
    Presenters registry;
    int old = 0, replaced = 0;
    auto fallback = [&](Pane p) { assert(p == Pane::Monitors); ++old; return true; };
    registry.Register(1, [&](Route const&) { ++replaced; return false; });
    assert(registry.Present({Page::Display}, all, fallback));
    registry.Register(0, [](Route const&) { return true; });
    assert(!registry.Present({Page::Display}, all, fallback));
    assert(registry.Present({Page::Display}, rescue, fallback));
    assert(old == 2 && replaced == 1);
}

void CheckState()
{
    auto raw = std::make_unique<TrayProtocol::Snapshot>();
    raw->monitorCount = 2;
    raw->backlight = 72;
    for (int i = 0; i < 2; ++i)
    {
        raw->monitors[i].online = true;
        wcscpy_s(raw->monitors[i].name, L"Desk");
        raw->monitors[i].id[0] = i ? 'B' : 'A';
    }
    raw->transferCount = 88;
    raw->audioOutputCount = -2;
    auto initial = Project(*raw);
    assert(initial.selected == L"smart:A" && !initial.screens[1].brightness);
    assert(initial.transfers == TrayProtocol::MaxTransferSlots && initial.outputs == 0);
    Store store(7);
    int notices = 0, writes = 0;
    store.Observe("panel", [](auto const&) { assert(false); });
    store.Observe("panel", [&](auto const&) { ++notices; });
    assert(store.Receive(initial, 7, 1));
    assert(store.Receive(initial, 7, 2));
    assert(!store.Receive(initial, 6, 100));
    assert(notices == 1 && !writes);
    auto sink = [&](Action const& action) { if (action.kind == Kind::Brightness) ++writes; return true; };
    Route a{Page::Display, L"smart:A", L"brightness"};
    auto first = store.Issue({Kind::Brightness, a, 73});
    assert(store.Dispatch(first, sink) == Result::Accepted);
    assert(store.Dispatch(first, sink) == Result::Stale);
    assert(store.State().screens[0].brightness == 72);
    auto send = [&](Action action) { return store.Dispatch(store.Issue(action), sink); };
    assert(send({Kind::Open, a}) == Result::Accepted);
    assert(send({Kind::Open, {Page::Keys}}) == Result::Accepted);
    assert(send({Kind::Back}) == Result::Accepted && store.Current() == a);
    assert(send({Kind::Forward}) == Result::Accepted && store.Current().page == Page::Keys);
    auto late = store.Issue({Kind::Brightness, a, 75});
    raw->monitorCount = 1;
    raw->monitors[0] = raw->monitors[1];
    store.Observe("panel", {});
    assert(store.Receive(Project(*raw), 7, 3));
    assert(!store.Receive(initial, 7, 2));
    assert(store.Dispatch(late, sink) == Result::Stale);
    assert(send({Kind::Back}) == Result::Accepted && store.Current() == Route{Page::Display});
    assert(send({Kind::Forward}) == Result::Accepted && store.Current().page == Page::Keys);
    Route b{Page::Display, L"smart:B"};
    assert(send({Kind::Brightness, b, 101}) == Result::Unavailable);
    assert(send({Kind::Brightness, b, 0}) == Result::Unavailable);
    raw->isScreenOff = true;
    assert(store.Receive(Project(*raw), 7, 4));
    assert(send({Kind::Brightness, b, 40}) == Result::Unavailable);
    raw->isScreenOff = false;
    raw->monitorCount = 2;
    assert(store.Receive(Project(*raw), 7, 5));
    assert(send({Kind::Brightness, b, 40}) == Result::Unavailable);
    assert(writes == 1 && notices == 1);
    raw->monitorCount = 1;
    raw->monitors[0].isManualSoftDisconnected = true;
    assert(!Project(*raw).screens[0].online);
    std::fill(std::begin(raw->monitors[0].id), std::end(raw->monitors[0].id), 'x');
    assert(Project(*raw).selected.empty());
    raw->monitorCount = 0;
    raw->hasBuiltinDisplay = true;
    raw->physicalDisplayCount = 1;
    raw->physicalDisplays[0].isBuiltin = true;
    wcscpy_s(raw->physicalDisplays[0].stableKey, L"LCD");
    assert(Project(*raw).selected == L"builtin:LCD");
}

void CheckPreferences()
{
    std::wifstream file("tests/ui-transition/record.json");
    std::wstring json;
    std::getline(file, json);
    auto record = ThemePreferences::Decode(json);
    assert(record && record->active.themeId == L"hybrid-neumorphism" && record->previous->appearance == L"system");
    assert(!ThemePreferences::Decode(L"{"));
    auto key = L"Software\\MiDisplay.UI.Tests." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
    HKEY root{};
    DWORD created{};
    assert(RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &root, &created) == ERROR_SUCCESS);
    assert(created == REG_CREATED_NEW_KEY);
    assert(!ThemePreferences::Read(root));
    assert(ThemePreferences::SaveConfirmed(*record, root));
    assert(ThemePreferences::Read(root) == record);
    json.replace(json.find(L"Version\":1"), 10, L"Version\":2");
    assert(RegSetKeyValueW(root, L"Software\\Wuhan\\MiDisplay", L"MiDisplay.UI.ThemeRecord", REG_SZ,
        json.c_str(), static_cast<DWORD>((json.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS);
    assert(!ThemePreferences::Read(root) && !ThemePreferences::SaveConfirmed(*record, root));
    RegCloseKey(root);
    assert(RegDeleteTreeW(HKEY_CURRENT_USER, key.c_str()) == ERROR_SUCCESS);
}

int main()
{
    winrt::init_apartment();
    CheckPolicy();
    CheckState();
    CheckPreferences();
    std::cout << "UITransition Windows tests passed\n";
}
