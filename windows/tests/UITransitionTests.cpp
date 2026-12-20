#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include "UIStagedPolicy.h"
#include "../UITransition.h"
#include "../UIThemeRecord.h"
#include <algorithm>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "windowsapp.lib")

using namespace UITransition;

inline void Require(bool cond, int line, char const* expr)
{
    if (!cond)
    {
        std::cerr << "REQUIRE failed at line " << line << ": " << expr << "\n";
        std::abort();
    }
}

#define REQUIRE(...) Require(static_cast<bool>(__VA_ARGS__), __LINE__, #__VA_ARGS__)

namespace
{
    std::filesystem::path ResolveFixture(std::string const& relPath)
    {
        std::filesystem::path direct(relPath);
        if (std::filesystem::exists(direct)) return direct;
        auto fromSource = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / relPath;
        if (std::filesystem::exists(fromSource)) return fromSource;
        return direct;
    }

    std::wstring ReadRawRegString(HKEY root, wchar_t const* subKey, wchar_t const* valueName)
    {
        DWORD type{};
        DWORD bytes{};
        REQUIRE(RegGetValueW(root, subKey, valueName, RRF_RT_ANY, &type, nullptr, &bytes) == ERROR_SUCCESS);
        REQUIRE(type == REG_SZ && bytes >= sizeof(wchar_t) && bytes % sizeof(wchar_t) == 0);
        std::wstring out(bytes / sizeof(wchar_t), L'\0');
        REQUIRE(RegGetValueW(root, subKey, valueName, RRF_RT_ANY, &type, out.data(), &bytes) == ERROR_SUCCESS);
        REQUIRE(type == REG_SZ);
        out.resize(bytes / sizeof(wchar_t) - 1);
        return out;
    }
}

void CheckPolicy()
{
    auto const production = Policy::Application();
    REQUIRE(production.enabled && production.batches == 255 && !production.candidate);
    auto const launchPolicy = Decode(Negotiate(production, Hello));
    for (unsigned page = 0; page < Batches.size(); ++page)
        REQUIRE(launchPolicy.Permits(static_cast<Page>(page), 255));
    auto all = StagedPolicy::Parse(L"1", L"", L"255", L"1");
    auto rescue = StagedPolicy::Parse(L"1", L"1", L"255", L"1");
    auto uiNewDefault = StagedPolicy::Parse(L"", L"", L"", L"", L"1");
    auto uiNewCustom = StagedPolicy::Parse(L"", L"", L"255", L"1", L"1");
    auto uiNewKill = StagedPolicy::Parse(L"", L"1", L"", L"1", L"1");
    auto defaultLaunch = StagedPolicy::Parse(L"", L"", L"", L"", L"");
    REQUIRE(!StagedPolicy::Parse(L"", L"", L"255", L"1").enabled);
    REQUIRE(!defaultLaunch.enabled && defaultLaunch.batches == 0 && !defaultLaunch.candidate);
    REQUIRE(!rescue.enabled && !rescue.candidate);
    REQUIRE(!uiNewKill.enabled && uiNewKill.batches == 0 && !uiNewKill.candidate);
    REQUIRE(uiNewDefault.enabled && uiNewDefault.batches == 255u && !uiNewDefault.candidate);
    REQUIRE(uiNewCustom.enabled && uiNewCustom.batches == 255u && uiNewCustom.candidate);
    auto uiNewP4bFallback = StagedPolicy::Parse(L"", L"", L"63", L"", L"1");
    auto uiNewM6Only = StagedPolicy::Parse(L"", L"", L"75", L"", L"1");
    auto uiNewM7NoM5 = StagedPolicy::Parse(L"", L"", L"223", L"", L"1");
    auto uiNewP4aFallback = StagedPolicy::Parse(L"", L"", L"7", L"", L"1");
    auto uiNewM3Only = StagedPolicy::Parse(L"", L"", L"11", L"", L"1");
    auto uiNewThroughM4 = StagedPolicy::Parse(L"", L"", L"31", L"", L"1");
    auto uiNewM3AndM5 = StagedPolicy::Parse(L"", L"", L"43", L"", L"1");
    auto uiNewDisableM2 = StagedPolicy::Parse(L"", L"", L"3", L"", L"1");
    auto uiNewDisableM1M2 = StagedPolicy::Parse(L"", L"", L"1", L"", L"1");
    REQUIRE(uiNewDefault.Permits(Page::Home, 63u));
    REQUIRE(uiNewDefault.Permits(Page::Theme, 63u));
    REQUIRE(uiNewDefault.Permits(Page::Display, 63u));
    REQUIRE(uiNewDefault.Permits(Page::Layout, 63u));
    REQUIRE(!uiNewDefault.Permits(Page::Layout, 3u));
    REQUIRE(uiNewDefault.Permits(Page::Peer, 255u));
    REQUIRE(uiNewDefault.Permits(Page::Kvm, 255u));
    REQUIRE(uiNewDefault.Permits(Page::Clip, 255u));
    REQUIRE(uiNewDefault.Permits(Page::Files, 255u));
    REQUIRE(uiNewDefault.Permits(Page::Audio, 255u));
    REQUIRE(uiNewDefault.Permits(Page::IO, 255u));
    REQUIRE(uiNewDefault.Permits(Page::Startup, 255u));
    REQUIRE(uiNewDefault.Permits(Page::Keys, 255u));
    REQUIRE(uiNewDefault.Permits(Page::Permissions, 255u));
    REQUIRE(uiNewDefault.Permits(Page::Updates, 255u));
    REQUIRE(uiNewDefault.Permits(Page::Logs, 255u));
    REQUIRE(!uiNewDefault.Permits(Page::Audio, 63u));
    REQUIRE(!uiNewDefault.Permits(Page::Startup, 75u));
    REQUIRE(uiNewP4bFallback.Permits(Page::Files, 255u) && !uiNewP4bFallback.Permits(Page::Audio, 255u) && !uiNewP4bFallback.Permits(Page::Startup, 255u));
    REQUIRE(uiNewM6Only.Permits(Page::Audio, 255u) && uiNewM6Only.Permits(Page::IO, 255u) && !uiNewM6Only.Permits(Page::Startup, 255u));
    REQUIRE(uiNewM7NoM5.Permits(Page::Audio, 255u) && uiNewM7NoM5.Permits(Page::Logs, 255u) && !uiNewM7NoM5.Permits(Page::Clip, 255u) && !uiNewM7NoM5.Permits(Page::Files, 255u));
    REQUIRE(uiNewP4aFallback.Permits(Page::Layout, 255u) && !uiNewP4aFallback.Permits(Page::Peer, 255u));
    REQUIRE(uiNewM3Only.Permits(Page::Peer, 255u) && !uiNewM3Only.Permits(Page::Layout, 255u) && !uiNewM3Only.Permits(Page::Kvm, 255u));
    REQUIRE(uiNewThroughM4.Permits(Page::Kvm, 255u) && !uiNewThroughM4.Permits(Page::Clip, 255u) && !uiNewThroughM4.Permits(Page::Files, 255u));
    REQUIRE(uiNewM3AndM5.Permits(Page::Peer, 255u) && uiNewM3AndM5.Permits(Page::Clip, 255u) && uiNewM3AndM5.Permits(Page::Files, 255u) && !uiNewM3AndM5.Permits(Page::Kvm, 255u));
    REQUIRE(uiNewDisableM2.Permits(Page::Display, 7u) && !uiNewDisableM2.Permits(Page::Layout, 7u));
    REQUIRE(uiNewDisableM1M2.Permits(Page::Home, 7u) && !uiNewDisableM1M2.Permits(Page::Display, 7u) && !uiNewDisableM1M2.Permits(Page::Layout, 7u));
    REQUIRE(StagedPolicy::Parse(L"1", L"", L"256", L"1").batches == 0);
    REQUIRE(StagedPolicy::Parse(L"", L"", L"bad", L"", L"1").batches == 0);
    REQUIRE(Negotiate(all, 0) == 1 && Negotiate(rescue, Hello) == 1);
    REQUIRE(Negotiate(uiNewKill, Hello) == 1);
    REQUIRE(Negotiate(all, Hello + 1) == 1 && !Decode(1).enabled && !Decode(-1).enabled);
    auto negotiated = Decode(Negotiate(all, Hello));
    REQUIRE(negotiated.enabled && negotiated.batches == 255 && negotiated.candidate);
    auto negotiatedNew = Decode(Negotiate(uiNewDefault, Hello));
    REQUIRE(negotiatedNew.enabled && negotiatedNew.batches == 255u && !negotiatedNew.candidate);

    std::ifstream routes(ResolveFixture("tests/ui-transition/routes.tsv"));
    REQUIRE(routes.is_open());
    std::string page, pane;
    unsigned required{}, i = 0;
    const char* pages[] = {"home","display","layout","peer","kvm","clip","files","audio","io",
                           "theme","startup","keys","permissions","updates","logs"};
    const char* panes[] = {"monitors","synergy","audio","general"};
    while (routes >> page >> pane >> required)
    {
        REQUIRE(i < std::size(pages) && page == pages[i]);
        auto target = static_cast<Page>(i++);
        REQUIRE(pane == panes[static_cast<unsigned>(Legacy(target))]);
        for (unsigned mask = 0; mask < 256; ++mask)
        {
            REQUIRE(all.Permits(target, mask) == ((mask & required) == required));
            REQUIRE(!rescue.Permits(target, mask));
        }
    }
    REQUIRE(i == 15);
    Presenters registry;
    int old = 0, replaced = 0;
    auto fallback = [&](Pane p) { REQUIRE(p == Pane::Monitors); ++old; return true; };
    registry.Register(1, [&](Route const&) { ++replaced; return false; });
    REQUIRE(registry.Present({Page::Display}, all, fallback));
    registry.Register(0, [](Route const&) { return true; });
    REQUIRE(!registry.Present({Page::Display}, all, fallback));
    REQUIRE(registry.Present({Page::Display}, rescue, fallback));
    REQUIRE(old == 2 && replaced == 1);
}

void CheckProjectionAndBrightness()
{
    auto raw = std::make_unique<TrayProtocol::Snapshot>();
    raw->monitorCount = 2;
    raw->selectedMonitor = 0;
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
    REQUIRE(initial.selected == L"smart:A" && initial.screens[0].brightness == 72 && !initial.screens[1].brightness);
    REQUIRE(initial.transfers == TrayProtocol::MaxTransferSlots && initial.outputs == 0);

    // Non-builtin brightness boundaries: reject 0 / -1 / 101, accept 1 / 100
    Store store(11);
    int writes = 0;
    auto sink = [&](Action const& action) { if (action.kind == Kind::Brightness) ++writes; return true; };
    auto send = [&](Action action) { return store.Dispatch(store.Issue(std::move(action)), sink); };
    uint64_t seq = 0;
    REQUIRE(store.Receive(initial, 11, ++seq));
    Route smartA{Page::Display, L"smart:A", L"brightness"};
    REQUIRE(send({Kind::Brightness, smartA, 0}) == Result::Unavailable);
    REQUIRE(send({Kind::Brightness, smartA, -1}) == Result::Unavailable);
    REQUIRE(send({Kind::Brightness, smartA, 101}) == Result::Unavailable);
    REQUIRE(send({Kind::Brightness, smartA, 1}) == Result::Accepted);
    REQUIRE(send({Kind::Brightness, smartA, 100}) == Result::Accepted);
    REQUIRE(writes == 2);

    // Out-of-bounds selectedMonitor (-1 and >= count)
    raw->selectedMonitor = -1;
    auto oobNeg = Project(*raw);
    REQUIRE(oobNeg.selected.empty() && !oobNeg.screens[0].brightness && !oobNeg.screens[1].brightness);
    REQUIRE(store.Receive(oobNeg, 11, ++seq));
    REQUIRE(send({Kind::Brightness, smartA, 50}) == Result::Unavailable);
    raw->selectedMonitor = 2;
    auto oobPos = Project(*raw);
    REQUIRE(oobPos.selected.empty() && !oobPos.screens[0].brightness && !oobPos.screens[1].brightness);
    raw->selectedMonitor = 0;

    // Missing brightness (backlight out of 0..100) and N3 availability rules
    raw->backlight = -1;
    auto missingBright = Project(*raw);
    REQUIRE(!missingBright.screens[0].brightness);
    REQUIRE(store.Receive(missingBright, 11, ++seq));
    REQUIRE(send({Kind::Brightness, smartA, 50}) == Result::Unavailable);

    // N3: Default-constructed Snapshot (backlight == 0, Unspecified) NEVER leaks as 0% on non-builtin
    {
        auto defSnap = std::make_unique<TrayProtocol::Snapshot>();
        defSnap->monitorCount = 1;
        defSnap->selectedMonitor = 0;
        defSnap->monitors[0].online = true;
        wcscpy_s(defSnap->monitors[0].name, L"Desk");
        defSnap->monitors[0].id[0] = 'A';
        auto defProj = Project(*defSnap);
        REQUIRE(!defProj.screens[0].brightness.has_value());
        REQUIRE(store.Receive(defProj, 11, ++seq));
        REQUIRE(send({Kind::Brightness, smartA, 50}) == Result::Unavailable);

        // Unknown availability with residual backlight = 60 -> std::nullopt
        defSnap->backlight = 60;
        defSnap->backlightAvailability = TrayProtocol::BacklightAvailability::Unknown;
        auto unknownProj = Project(*defSnap);
        REQUIRE(!unknownProj.screens[0].brightness.has_value());

        // Unsupported availability with residual backlight = 60 -> std::nullopt
        defSnap->backlightAvailability = TrayProtocol::BacklightAvailability::Unsupported;
        auto unsupProj = Project(*defSnap);
        REQUIRE(!unsupProj.screens[0].brightness.has_value());

        // Known availability with 0 on non-builtin while !isScreenOff -> std::nullopt
        defSnap->backlight = 0;
        defSnap->backlightAvailability = TrayProtocol::BacklightAvailability::Known;
        auto knownZeroProj = Project(*defSnap);
        REQUIRE(!knownZeroProj.screens[0].brightness.has_value());

        // Known availability with 1..100 -> valid reading
        defSnap->backlight = 1;
        auto knownMinProj = Project(*defSnap);
        REQUIRE(knownMinProj.screens[0].brightness == 1);
        defSnap->backlight = 100;
        auto knownMaxProj = Project(*defSnap);
        REQUIRE(knownMaxProj.screens[0].brightness == 100);
    }
    raw->backlight = 72;

    // SelectScreen routing via Store
    {
        int selectedCalls = 0;
        auto selSink = [&](Action const& act) {
            if (act.kind == Kind::SelectScreen) ++selectedCalls;
            return true;
        };
        REQUIRE(store.Receive(initial, 11, ++seq));
        REQUIRE(store.Dispatch(store.Issue({Kind::SelectScreen, Route{Page::Display, L"smart:B"}}), selSink) == Result::Accepted);
        REQUIRE(store.Dispatch(store.Issue({Kind::SelectScreen, Route{Page::Display, L"smart:MISSING"}}), selSink) == Result::Unavailable);
        REQUIRE(selectedCalls == 1);
    }

    // Empty stableKey (external/DDC)
    auto ext = std::make_unique<TrayProtocol::Snapshot>();
    ext->monitorCount = 1;
    ext->selectedMonitor = 0;
    ext->backlight = 55;
    ext->monitors[0].backend = TrayProtocol::DisplayBackend::Ddc;
    ext->monitors[0].online = true;
    wcscpy_s(ext->monitors[0].name, L"Ext");
    auto emptyKeyProj = Project(*ext);
    REQUIRE(emptyKeyProj.selected.empty() && emptyKeyProj.screens[0].id.empty());
    REQUIRE(store.Receive(emptyKeyProj, 11, ++seq));
    REQUIRE(send({Kind::Brightness, Route{Page::Display, L""}, 50}) == Result::Unavailable);

    // Duplicate stableKey (external/DDC)
    ext->monitorCount = 2;
    ext->monitors[1] = ext->monitors[0];
    wcscpy_s(ext->monitors[0].stableKey, L"DUP-KEY");
    wcscpy_s(ext->monitors[1].stableKey, L"DUP-KEY");
    auto dupKeyProj = Project(*ext);
    REQUIRE(dupKeyProj.selected.empty() && !dupKeyProj.Target(L"external:DUP-KEY"));
    REQUIRE(store.Receive(dupKeyProj, 11, ++seq));
    REQUIRE(send({Kind::Brightness, Route{Page::Display, L"external:DUP-KEY"}, 50}) == Result::Unavailable);

    // N1: Realistic Windows CCD monitorDevicePath lengths (82, 105, 127) resolve cleanly;
    // FormatStableKey compacts 180+ char keys without collision; raw overflow (159/160) still rejected.
    ext->monitorCount = 1;
    auto makeCcdKey = [](size_t len, wchar_t tag) {
        std::wstring base = L"\\\\?\\DISPLAY#DELA1B2#5&1a2b3c&0&UID4352#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}";
        while (base.size() < len) base.push_back(tag);
        base.resize(len);
        return base;
    };
    for (size_t ccdLen : {size_t(82), size_t(105), size_t(127)})
    {
        std::wstring ccdKey = TrayProtocol::FormatStableKey(makeCcdKey(ccdLen, L'X'));
        REQUIRE(ccdKey.size() == ccdLen);
        wcscpy_s(ext->monitors[0].stableKey, ccdKey.c_str());
        auto ccdProj = Project(*ext);
        REQUIRE(ccdProj.selected == L"external:" + ccdKey);
        REQUIRE(store.Receive(ccdProj, 11, ++seq));
        REQUIRE(send({Kind::Brightness, Route{Page::Display, L"external:" + ccdKey}, 0}) == Result::Unavailable);
        REQUIRE(send({Kind::Brightness, Route{Page::Display, L"external:" + ccdKey}, 1}) == Result::Accepted);
        REQUIRE(send({Kind::Brightness, Route{Page::Display, L"external:" + ccdKey}, 100}) == Result::Accepted);
    }

    // Compact 180+ char keys without collision
    std::wstring longPrefix(150, L'P');
    std::wstring longA = TrayProtocol::FormatStableKey(longPrefix + std::wstring(35, L'A'));
    std::wstring longB = TrayProtocol::FormatStableKey(longPrefix + std::wstring(35, L'B'));
    REQUIRE(longA.size() == 141 && longB.size() == 141 && longA != longB);
    REQUIRE(longA.starts_with(L"h64:") && longB.starts_with(L"h64:"));
    REQUIRE(TrayProtocol::FormatStableKey(longA) == longA);
    wcscpy_s(ext->monitors[0].stableKey, longA.c_str());
    auto compactProj = Project(*ext);
    REQUIRE(compactProj.selected == L"external:" + longA);

    // Defensive rejection of raw unformatted overflow (StableKeyCapacity - 1 and StableKeyCapacity)
    std::wstring keyOverflow1(TrayProtocol::StableKeyCapacity - 1, L'k');
    wcscpy_s(ext->monitors[0].stableKey, keyOverflow1.c_str());
    auto truncOverflow1 = Project(*ext);
    REQUIRE(truncOverflow1.selected.empty() && truncOverflow1.screens[0].id.empty());
    REQUIRE(store.Receive(truncOverflow1, 11, ++seq));
    REQUIRE(send({Kind::Brightness, Route{Page::Display, L"external:" + keyOverflow1}, 50}) == Result::Unavailable);

    std::fill(std::begin(ext->monitors[0].stableKey), std::end(ext->monitors[0].stableKey), L'k');
    auto truncOverflowFull = Project(*ext);
    REQUIRE(truncOverflowFull.selected.empty() && truncOverflowFull.screens[0].id.empty());

    std::wstring keyValidMax(TrayProtocol::StableKeyCapacity - 2, L'k');
    wcscpy_s(ext->monitors[0].stableKey, keyValidMax.c_str());
    auto validMax = Project(*ext);
    REQUIRE(validMax.selected == L"external:" + keyValidMax);
    REQUIRE(store.Receive(validMax, 11, ++seq));
    REQUIRE(send({Kind::Brightness, Route{Page::Display, L"external:" + keyValidMax}, 0}) == Result::Unavailable);
    REQUIRE(send({Kind::Brightness, Route{Page::Display, L"external:" + keyValidMax}, 1}) == Result::Accepted);
    REQUIRE(send({Kind::Brightness, Route{Page::Display, L"external:" + keyValidMax}, 100}) == Result::Accepted);

    // Offline, auto soft-disconnected, manual soft-disconnected, sleeping -> Brightness rejected
    ext->monitors[0].online = false;
    auto offlineProj = Project(*ext);
    REQUIRE(!offlineProj.screens[0].online && !offlineProj.screens[0].brightness);
    REQUIRE(store.Receive(offlineProj, 11, ++seq));
    REQUIRE(send({Kind::Brightness, Route{Page::Display, L"external:" + keyValidMax}, 50}) == Result::Unavailable);

    ext->monitors[0].online = true;
    ext->monitors[0].isAutoSoftDisconnected = true;
    auto autoSoftProj = Project(*ext);
    REQUIRE(!autoSoftProj.screens[0].online && !autoSoftProj.screens[0].brightness);
    REQUIRE(store.Receive(autoSoftProj, 11, ++seq));
    REQUIRE(send({Kind::Brightness, Route{Page::Display, L"external:" + keyValidMax}, 50}) == Result::Unavailable);

    ext->monitors[0].isAutoSoftDisconnected = false;
    ext->monitors[0].isManualSoftDisconnected = true;
    auto manualSoftProj = Project(*ext);
    REQUIRE(!manualSoftProj.screens[0].online && !manualSoftProj.screens[0].brightness);
    REQUIRE(store.Receive(manualSoftProj, 11, ++seq));
    REQUIRE(send({Kind::Brightness, Route{Page::Display, L"external:" + keyValidMax}, 50}) == Result::Unavailable);

    ext->monitors[0].isManualSoftDisconnected = false;
    ext->isScreenOff = true;
    auto sleepProj = Project(*ext);
    REQUIRE(sleepProj.screens[0].sleeping && sleepProj.screens[0].brightness == 0);
    REQUIRE(store.Receive(sleepProj, 11, ++seq));
    REQUIRE(send({Kind::Brightness, Route{Page::Display, L"external:" + keyValidMax}, 50}) == Result::Unavailable);

    // Truncated Smart id (39 and 40 chars)
    raw->monitorCount = 1;
    std::fill(std::begin(raw->monitors[0].id), std::end(raw->monitors[0].id), 'x');
    REQUIRE(Project(*raw).selected.empty());
    raw->monitors[0].id[39] = '\0';
    REQUIRE(Project(*raw).selected.empty());

    // Builtin display: 0 allowed, 100 allowed, -1/101 rejected; missing brightness / soft-disconnected / truncated key rejected
    auto builtin = std::make_unique<TrayProtocol::Snapshot>();
    builtin->monitorCount = 0;
    builtin->hasBuiltinDisplay = true;
    builtin->builtinBrightnessSupported = false;
    builtin->builtinBrightness = 0;
    wcscpy_s(builtin->builtinDisplayName, L"Built-in LCD");
    builtin->physicalDisplayCount = 1;
    builtin->physicalDisplays[0].isBuiltin = true;
    wcscpy_s(builtin->physicalDisplays[0].stableKey, L"LCD");

    auto builtinNoBright = Project(*builtin);
    REQUIRE(builtinNoBright.selected == L"builtin:LCD" && !builtinNoBright.screens[0].brightness);
    REQUIRE(store.Receive(builtinNoBright, 11, ++seq));
    REQUIRE(send({Kind::Brightness, Route{Page::Display, L"builtin:LCD"}, 0}) == Result::Unavailable);

    builtin->builtinBrightnessSupported = true;
    builtin->builtinBrightness = 0;
    auto builtinZero = Project(*builtin);
    REQUIRE(builtinZero.selected == L"builtin:LCD" && builtinZero.screens[0].brightness == 0);
    REQUIRE(store.Receive(builtinZero, 11, ++seq));
    Route builtinRoute{Page::Display, L"builtin:LCD"};
    REQUIRE(send({Kind::Brightness, builtinRoute, 0}) == Result::Accepted);
    REQUIRE(send({Kind::Brightness, builtinRoute, 100}) == Result::Accepted);
    REQUIRE(send({Kind::Brightness, builtinRoute, -1}) == Result::Unavailable);
    REQUIRE(send({Kind::Brightness, builtinRoute, 101}) == Result::Unavailable);

    builtin->physicalDisplays[0].isSoftDisconnected = true;
    auto builtinSoft = Project(*builtin);
    REQUIRE(!builtinSoft.screens[0].online && !builtinSoft.screens[0].brightness);
    REQUIRE(store.Receive(builtinSoft, 11, ++seq));
    REQUIRE(send({Kind::Brightness, builtinRoute, 50}) == Result::Unavailable);

    builtin->physicalDisplays[0].isSoftDisconnected = false;
    wcscpy_s(builtin->physicalDisplays[0].stableKey, keyOverflow1.c_str());
    auto builtinTrunc = Project(*builtin);
    REQUIRE(builtinTrunc.selected.empty());
    REQUIRE(store.Receive(builtinTrunc, 11, ++seq));
    REQUIRE(send({Kind::Brightness, Route{Page::Display, L"builtin:" + keyOverflow1}, 50}) == Result::Unavailable);
}

void CheckObservers()
{
    // Q2: Replacing an observer inside an earlier callback must NOT execute old OR new in the current round;
    // new observer executes once on the next Receive.
    Store store(21);
    int firstCount = 0, oldSecondCount = 0, newSecondCount = 0;
    store.Observe("first", [&](Summary const&) {
        ++firstCount;
        if (firstCount == 1)
        {
            store.Observe("second", [&](Summary const&) { ++newSecondCount; });
        }
    });
    store.Observe("second", [&](Summary const&) { ++oldSecondCount; });

    Summary s1;
    s1.connected = true;
    REQUIRE(store.Receive(s1, 21, 1));
    REQUIRE(firstCount == 1 && oldSecondCount == 0 && newSecondCount == 0);

    Summary s2;
    s2.connected = false;
    REQUIRE(store.Receive(s2, 21, 2));
    REQUIRE(firstCount == 2 && oldSecondCount == 0 && newSecondCount == 1);

    // Deterministic registration order even when keys are reverse-alphabetical
    Store orderStore(22);
    std::vector<std::string> order;
    orderStore.Observe("z_first", [&](Summary const&) { order.push_back("z_first"); });
    orderStore.Observe("a_second", [&](Summary const&) { order.push_back("a_second"); });
    REQUIRE(orderStore.Receive(s1, 22, 1));
    REQUIRE((order == std::vector<std::string>{"z_first", "a_second"}));

    // Unsubscribing "second" inside "first" suppresses "second" in the current round
    Store unsubStore(23);
    int unsubSecond = 0;
    unsubStore.Observe("first", [&](Summary const&) { unsubStore.Observe("second", {}); });
    unsubStore.Observe("second", [&](Summary const&) { ++unsubSecond; });
    REQUIRE(unsubStore.Receive(s1, 23, 1));
    REQUIRE(unsubSecond == 0);

    // Nested Receive inside "first" aborts the outer broadcast immediately
    Store nestedStore(24);
    std::vector<bool> secondSeen;
    bool triggered = false;
    nestedStore.Observe("first", [&](Summary const&) {
        if (!triggered)
        {
            triggered = true;
            Summary inner;
            inner.connected = false;
            inner.outputs = 3;
            REQUIRE(nestedStore.Receive(inner, 24, 2));
        }
    });
    nestedStore.Observe("second", [&](Summary const& snap) {
        secondSeen.push_back(snap.connected);
    });
    REQUIRE(nestedStore.Receive(s1, 24, 1));
    REQUIRE((secondSeen == std::vector<bool>{false}));
}

void CheckNavigation()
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
    auto initial = Project(*raw);

    Store store(7);
    int notices = 0, writes = 0;
    store.Observe("panel", [](auto const&) { REQUIRE(false); });
    store.Observe("panel", [&](auto const&) { ++notices; });
    REQUIRE(store.Receive(initial, 7, 1));
    REQUIRE(store.Receive(initial, 7, 2));
    REQUIRE(!store.Receive(initial, 6, 100));
    REQUIRE(notices == 1 && !writes);

    auto sink = [&](Action const& action) { if (action.kind == Kind::Brightness) ++writes; return true; };
    Route a{Page::Display, L"smart:A", L"brightness"};
    auto first = store.Issue({Kind::Brightness, a, 73});
    REQUIRE(store.Dispatch(first, sink) == Result::Accepted);
    REQUIRE(store.Dispatch(first, sink) == Result::Stale);
    REQUIRE(store.State().screens[0].brightness == 72);

    auto send = [&](Action action) { return store.Dispatch(store.Issue(std::move(action)), sink); };
    REQUIRE(send({Kind::Open, a}) == Result::Accepted);
    REQUIRE(send({Kind::Open, {Page::Keys}}) == Result::Accepted);
    REQUIRE(send({Kind::Back}) == Result::Accepted && store.Current() == a);
    REQUIRE(send({Kind::Forward}) == Result::Accepted && store.Current().page == Page::Keys);

    auto late = store.Issue({Kind::Brightness, a, 75});
    raw->monitorCount = 1;
    raw->monitors[0] = raw->monitors[1];
    store.Observe("panel", {});
    REQUIRE(store.Receive(Project(*raw), 7, 3));
    REQUIRE(!store.Receive(initial, 7, 2));
    REQUIRE(store.Dispatch(late, sink) == Result::Stale);
    REQUIRE(send({Kind::Back}) == Result::Accepted && store.Current() == Route{Page::Display});
    REQUIRE(send({Kind::Forward}) == Result::Accepted && store.Current().page == Page::Keys);
    REQUIRE(writes == 1 && notices == 1);

    // Q1 Scenario 1: home -> display(A) -> display(list), unplug A:
    // 1st Back skips degraded display(A) == display(list) and lands directly on home;
    // 2nd Back returns Unavailable without mutating stack; Forward returns to display(list).
    {
        Store nav(31);
        Summary withA;
        withA.screens.push_back(Screen{L"smart:A", L"A", true, 50, false});
        withA.selected = L"smart:A";
        REQUIRE(nav.Receive(withA, 31, 1));

        std::vector<Route> seen;
        auto recSink = [&](Action const& act) {
            if (act.kind == Kind::Open) seen.push_back(act.route);
            return true;
        };
        auto navSend = [&](Action act) { return nav.Dispatch(nav.Issue(std::move(act)), recSink); };
        REQUIRE(navSend({Kind::Open, Route{Page::Display, L"smart:A"}}) == Result::Accepted);
        REQUIRE(navSend({Kind::Open, Route{Page::Display}}) == Result::Accepted);
        REQUIRE(nav.Current() == Route{Page::Display});

        Summary withoutA;
        REQUIRE(nav.Receive(withoutA, 31, 2));
        seen.clear();
        REQUIRE(navSend({Kind::Back}) == Result::Accepted);
        REQUIRE(nav.Current() == Route{Page::Home});
        REQUIRE((seen == std::vector<Route>{Route{Page::Home}}));

        seen.clear();
        REQUIRE(navSend({Kind::Back}) == Result::Unavailable);
        REQUIRE(nav.Current() == Route{Page::Home});
        REQUIRE(seen.empty());

        REQUIRE(navSend({Kind::Forward}) == Result::Accepted);
        REQUIRE(nav.Current() == Route{Page::Display});
        REQUIRE((seen == std::vector<Route>{Route{Page::Display}}));
    }

    // Q1 Scenario 2: Entire past stack degrades to current_ -> Back returns Unavailable and preserves past_;
    // after A is restored, Back recovers display(A).
    {
        Store nav(32);
        Summary withAB;
        withAB.screens.push_back(Screen{L"smart:A", L"A", true, 50, false});
        withAB.screens.push_back(Screen{L"smart:B", L"B", true, 60, false});
        withAB.selected = L"smart:A";
        REQUIRE(nav.Receive(withAB, 32, 1));

        auto okSink = [](Action const&) { return true; };
        auto navSend = [&](Action act) { return nav.Dispatch(nav.Issue(std::move(act)), okSink); };
        for (int step = 0; step < 65; ++step)
        {
            Route r{Page::Display, (step % 2 == 0) ? L"smart:A" : L"smart:B"};
            REQUIRE(navSend({Kind::Open, r}) == Result::Accepted);
        }
        // step 64 was even -> current is smart:A, home has been evicted from 64-item past
        REQUIRE(nav.Current() == Route{Page::Display, L"smart:A"});
        REQUIRE(navSend({Kind::Open, Route{Page::Display}}) == Result::Accepted);
        REQUIRE(nav.Current() == Route{Page::Display});

        Summary empty;
        REQUIRE(nav.Receive(empty, 32, 2));
        REQUIRE(navSend({Kind::Back}) == Result::Unavailable);
        REQUIRE(nav.Current() == Route{Page::Display});

        // Restore A: preserved past still has display(A) on top
        Summary onlyA;
        onlyA.screens.push_back(Screen{L"smart:A", L"A", true, 50, false});
        onlyA.selected = L"smart:A";
        REQUIRE(nav.Receive(onlyA, 32, 3));
        REQUIRE(navSend({Kind::Back}) == Result::Accepted);
        REQUIRE(nav.Current() == Route{Page::Display, L"smart:A"});
    }

    // Q1 Scenario 3: sink failure rolls back Open / Back / Forward completely
    {
        Store nav(33);
        bool allow = true;
        auto toggleSink = [&](Action const&) { return allow; };
        auto navSend = [&](Action act) { return nav.Dispatch(nav.Issue(std::move(act)), toggleSink); };

        REQUIRE(navSend({Kind::Open, Route{Page::Keys}}) == Result::Accepted);
        allow = false;
        REQUIRE(navSend({Kind::Open, Route{Page::Audio}}) == Result::Unavailable);
        REQUIRE(nav.Current() == Route{Page::Keys});

        REQUIRE(navSend({Kind::Back}) == Result::Unavailable);
        REQUIRE(nav.Current() == Route{Page::Keys});

        allow = true;
        REQUIRE(navSend({Kind::Back}) == Result::Accepted);
        REQUIRE(nav.Current() == Route{Page::Home});

        allow = false;
        REQUIRE(navSend({Kind::Forward}) == Result::Unavailable);
        REQUIRE(nav.Current() == Route{Page::Home});

        allow = true;
        REQUIRE(navSend({Kind::Forward}) == Result::Accepted);
        REQUIRE(nav.Current() == Route{Page::Keys});
    }

    // Q1 Scenario 4: 65 Opens -> 64-item cap, 64 Backs, 64 Forwards
    {
        Store nav(34);
        auto okSink = [](Action const&) { return true; };
        auto navSend = [&](Action act) { return nav.Dispatch(nav.Issue(std::move(act)), okSink); };

        for (int n = 1; n <= 65; ++n)
        {
            Route r{Page::Theme, L"", L"step-" + std::to_wstring(n)};
            REQUIRE(navSend({Kind::Open, r}) == Result::Accepted);
            REQUIRE(nav.Current() == r);
        }
        for (int n = 64; n >= 1; --n)
        {
            REQUIRE(navSend({Kind::Back}) == Result::Accepted);
            REQUIRE(nav.Current() == Route{Page::Theme, L"", L"step-" + std::to_wstring(n)});
        }
        REQUIRE(navSend({Kind::Back}) == Result::Unavailable);
        REQUIRE(nav.Current() == Route{Page::Theme, L"", L"step-1"});

        for (int n = 2; n <= 65; ++n)
        {
            REQUIRE(navSend({Kind::Forward}) == Result::Accepted);
            REQUIRE(nav.Current() == Route{Page::Theme, L"", L"step-" + std::to_wstring(n)});
        }
        REQUIRE(navSend({Kind::Forward}) == Result::Unavailable);
        REQUIRE(nav.Current() == Route{Page::Theme, L"", L"step-65"});
    }

    // Q1 Scenario 5: Already at display(list), Open(display(missing)) does not push duplicate history
    {
        Store nav(35);
        auto okSink = [](Action const&) { return true; };
        auto navSend = [&](Action act) { return nav.Dispatch(nav.Issue(std::move(act)), okSink); };

        REQUIRE(navSend({Kind::Open, Route{Page::Display}}) == Result::Accepted);
        REQUIRE(navSend({Kind::Open, Route{Page::Display, L"smart:MISSING"}}) == Result::Accepted);
        REQUIRE(nav.Current() == Route{Page::Display});
        REQUIRE(navSend({Kind::Back}) == Result::Accepted);
        REQUIRE(nav.Current() == Route{Page::Home});
        REQUIRE(navSend({Kind::Back}) == Result::Unavailable);

        // Layout degradation and invalid Page enum
        REQUIRE(navSend({Kind::Open, Route{Page::Layout, L"smart:MISSING"}}) == Result::Accepted);
        REQUIRE(nav.Current() == Route{Page::Layout});
        REQUIRE(navSend({Kind::Open, Route{static_cast<Page>(99)}}) == Result::Unavailable);
        REQUIRE(nav.Current() == Route{Page::Layout});
    }
}

void CheckPreferences()
{
    constexpr wchar_t SubKey[] = L"Software\\Wuhan\\MiDisplay";
    constexpr wchar_t ValueName[] = L"MiDisplay.UI.ThemeRecord";
    constexpr wchar_t LegacyName[] = L"LegacyValue";

    std::wifstream file(ResolveFixture("tests/ui-transition/record.json"));
    REQUIRE(file.is_open());
    std::wstring json;
    std::getline(file, json);
    auto record = ThemePreferences::Decode(json);
    REQUIRE(record && record->active.themeId == L"hybrid-neumorphism" && record->previous && record->previous->appearance == L"system");

    // Q5: explicit "previous": null and omitted "previous" both decode cleanly with !previous
    auto nullPrev = ThemePreferences::Decode(
        L"{\"recordVersion\":1,\"active\":{\"themeId\":\"hybrid-neumorphism\",\"version\":\"1.0.0\",\"appearance\":\"dark\"},\"previous\":null}");
    REQUIRE(nullPrev && nullPrev->active.themeId == L"hybrid-neumorphism" && !nullPrev->previous);

    auto omittedPrev = ThemePreferences::Decode(
        L"{\"recordVersion\":1,\"active\":{\"themeId\":\"hybrid-neumorphism\",\"version\":\"1.0.0\",\"appearance\":\"light\"}}");
    REQUIRE(omittedPrev && omittedPrev->active.appearance == L"light" && !omittedPrev->previous);

    // Invalid JSON, invalid field types, and invalid appearance enum all rejected
    REQUIRE(!ThemePreferences::Decode(L"{"));
    REQUIRE(!ThemePreferences::Decode(
        L"{\"recordVersion\":\"1\",\"active\":{\"themeId\":\"a\",\"version\":\"1\",\"appearance\":\"dark\"}}"));
    REQUIRE(!ThemePreferences::Decode(
        L"{\"recordVersion\":1,\"active\":\"bad\"}"));
    REQUIRE(!ThemePreferences::Decode(
        L"{\"recordVersion\":1,\"active\":{\"themeId\":\"a\",\"version\":\"1\",\"appearance\":\"dark\"},\"previous\":123}"));
    REQUIRE(!ThemePreferences::Decode(
        L"{\"recordVersion\":1,\"active\":{\"themeId\":42,\"version\":\"1\",\"appearance\":\"dark\"}}"));
    REQUIRE(!ThemePreferences::Decode(
        L"{\"recordVersion\":1,\"active\":{\"themeId\":\"a\",\"version\":\"1\",\"appearance\":\"midnight\"}}"));

    auto key = L"Software\\MiDisplay.UI.Tests." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
    HKEY root{};
    DWORD created{};
    REQUIRE(RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &root, &created) == ERROR_SUCCESS);
    REQUIRE(created == REG_CREATED_NEW_KEY);

    // Seed an unrelated legacy value under the same registry key to confirm zero collateral changes
    DWORD const legacySeed = 42u;
    REQUIRE(RegSetKeyValueW(root, SubKey, LegacyName, REG_DWORD, &legacySeed, static_cast<DWORD>(sizeof(legacySeed))) == ERROR_SUCCESS);

    REQUIRE(!ThemePreferences::Read(root));
    REQUIRE(ThemePreferences::SaveConfirmed(*record, root));
    REQUIRE(ThemePreferences::Read(root) == record);

    // Invalid appearance enum rejected by SaveConfirmed without overwriting existing valid record
    ThemeRecord badAppearance{{L"hybrid-neumorphism", L"1.0.0", L"midnight"}, {}};
    REQUIRE(!ThemePreferences::SaveConfirmed(badAppearance, root));
    REQUIRE(ThemePreferences::Read(root) == record);

    // Exact 4096 UTF-16 code units: Decode and SaveConfirmed both succeed
    ThemeRecord probe{{L"a", L"1.0.0", L"dark"}, {}};
    REQUIRE(ThemePreferences::SaveConfirmed(probe, root));
    auto probeRaw = ReadRawRegString(root, SubKey, ValueName);
    REQUIRE(probeRaw.size() < 4096);
    size_t const exactThemeLen = 1 + (4096 - probeRaw.size());
    ThemeRecord exact4096{{std::wstring(exactThemeLen, L'a'), L"1.0.0", L"dark"}, {}};
    REQUIRE(ThemePreferences::SaveConfirmed(exact4096, root));
    auto raw4096 = ReadRawRegString(root, SubKey, ValueName);
    REQUIRE(raw4096.size() == 4096);
    REQUIRE(ThemePreferences::Decode(raw4096) == exact4096);
    REQUIRE(ThemePreferences::Read(root) == exact4096);

    // 4097 UTF-16 code units: Decode rejects, SaveConfirmed rejects and preserves existing registry bytes verbatim
    ThemeRecord over4097{{std::wstring(exactThemeLen + 1, L'a'), L"1.0.0", L"dark"}, {}};
    REQUIRE(!ThemePreferences::SaveConfirmed(over4097, root));
    REQUIRE(ThemePreferences::Read(root) == exact4096);

    std::wstring raw4097 = raw4096;
    auto pos = raw4097.find(std::wstring(exactThemeLen, L'a'));
    REQUIRE(pos != std::wstring::npos);
    raw4097.insert(pos, 1, L'a');
    REQUIRE(raw4097.size() == 4097);
    REQUIRE(!ThemePreferences::Decode(raw4097));
    REQUIRE(RegSetKeyValueW(root, SubKey, ValueName, REG_SZ, raw4097.c_str(),
        static_cast<DWORD>((raw4097.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS);
    REQUIRE(!ThemePreferences::Read(root));
    REQUIRE(!ThemePreferences::SaveConfirmed(*record, root));
    REQUIRE(ReadRawRegString(root, SubKey, ValueName) == raw4097);

    // Non-REG_SZ (REG_DWORD): Read returns empty, SaveConfirmed returns false and leaves REG_DWORD untouched
    DWORD const wrongTypeVal = 0x12345678u;
    REQUIRE(RegSetKeyValueW(root, SubKey, ValueName, REG_DWORD, &wrongTypeVal, static_cast<DWORD>(sizeof(wrongTypeVal))) == ERROR_SUCCESS);
    REQUIRE(!ThemePreferences::Read(root));
    REQUIRE(!ThemePreferences::SaveConfirmed(*record, root));
    {
        DWORD type{}, outVal{}, outBytes = static_cast<DWORD>(sizeof(outVal));
        REQUIRE(RegGetValueW(root, SubKey, ValueName, RRF_RT_ANY, &type, &outVal, &outBytes) == ERROR_SUCCESS);
        REQUIRE(type == REG_DWORD && outBytes == sizeof(DWORD) && outVal == wrongTypeVal);
    }

    // Future recordVersion (2) and corrupted JSON: Read returns empty, SaveConfirmed returns false, zero byte change
    std::wstring futureJson = json;
    futureJson.replace(futureJson.find(L"Version\":1"), 10, L"Version\":2");
    for (std::wstring const& badPayload : {futureJson, std::wstring(L"{")})
    {
        REQUIRE(RegSetKeyValueW(root, SubKey, ValueName, REG_SZ, badPayload.c_str(),
            static_cast<DWORD>((badPayload.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS);
        REQUIRE(!ThemePreferences::Read(root));
        REQUIRE(!ThemePreferences::SaveConfirmed(*record, root));
        REQUIRE(ReadRawRegString(root, SubKey, ValueName) == badPayload);
    }

    // Legacy sibling value remains untouched
    {
        DWORD type{}, legacyOut{}, outBytes = static_cast<DWORD>(sizeof(legacyOut));
        REQUIRE(RegGetValueW(root, SubKey, LegacyName, RRF_RT_ANY, &type, &legacyOut, &outBytes) == ERROR_SUCCESS);
        REQUIRE(type == REG_DWORD && outBytes == sizeof(DWORD) && legacyOut == legacySeed);
    }

    RegCloseKey(root);
    REQUIRE(RegDeleteTreeW(HKEY_CURRENT_USER, key.c_str()) == ERROR_SUCCESS);
}

int main()
{
    winrt::init_apartment();
    CheckPolicy();
    CheckProjectionAndBrightness();
    CheckObservers();
    CheckNavigation();
    CheckPreferences();
    std::cout << "UITransition Windows tests passed\n";
}
