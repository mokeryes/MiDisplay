#pragma once
#include "../../windows/TrayProtocol.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <string>

namespace G3
{
using namespace TrayProtocol;
constexpr ULONG_PTR DisplayCommandId = 0x473301;
enum Op : uint32_t
{
    Select = 1,
    Light,
    Input,
    Power,
    Refresh,
    All
};
struct Request
{
    uint64_t serial;
    uint32_t key, generation, op, value;
};
static_assert(sizeof(Request) == 24);
struct CommandPacket
{
    Request req{};
    char id[40]{};
    wchar_t stableKey[96]{};
};
static_assert(std::is_trivially_copyable_v<CommandPacket>);
inline bool disconnected(const MonitorTabItem &tab)
{
    return tab.isManualSoftDisconnected || tab.isAutoSoftDisconnected;
}
inline bool matches(const CommandPacket &pkt, const MonitorTabItem &tab)
{
    return pkt.id[0] && !std::memcmp(pkt.id, tab.id, sizeof pkt.id) &&
           !std::memcmp(pkt.stableKey, tab.stableKey, sizeof pkt.stableKey);
}
inline bool allowed(const Request &request, const Snapshot &s)
{
    if (!request.serial || s.monitorCount < 0 || s.monitorCount > MaxMonitors)
        return false;
    if (request.op == Refresh || request.op == All)
        return request.key == 0;
    if (request.key == MaxMonitors + 1)
        return request.op == Light && s.hasBuiltinDisplay && s.builtinBrightnessSupported && request.value <= 100;
    if (request.key < 1 || request.key > unsigned(s.monitorCount))
        return false;
    auto &t = s.monitors[request.key - 1];
    switch (request.op)
    {
    case Select:
        return true;
    case Light:
        return request.value <= 100 && t.online && !disconnected(t);
    case Power:
        return request.value <= 1 && (request.value == 1) == disconnected(t) &&
               (request.value == 1 || s.physicalDisplayCount >= 2);
    case Input:
        if (!t.online)
            return false;
        if (t.backend == DisplayBackend::Smart)
        {
            constexpr uint32_t codes[]{29, 23, 24, 30};
            for (int i = 0; i < 4; i++)
                if ((t.supportedInputsMask & (1 << i)) && codes[i] == request.value)
                    return true;
        }
        else if (t.backend == DisplayBackend::Ddc && t.supportsDdcInput && s.selectedMonitor == int(request.key) - 1)
        {
            for (int i = 0; i < std::clamp(s.ddcInputCount, 0, MaxDdcInputs); i++)
                if (((uint32_t(s.ddcInputs[i].vcpOpcode) << 16) | s.ddcInputs[i].code) == request.value)
                    return true;
        }
        return false;
    default:
        return false;
    }
}
} // namespace G3
