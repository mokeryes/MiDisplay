#pragma once
#include "g3.hpp"
#include <map>
#include <memory>
#include <sstream>

namespace G3
{
template <size_t N> inline std::string text(const wchar_t (&value)[N])
{
    char bytes[N * 4]{};
    const int length =
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, int(std::find(value, value + N, L'\0') - value),
                            bytes, int(sizeof bytes), nullptr, nullptr);
    std::string out;
    for (int j = 0; j < length; j++)
    {
        if (bytes[j] == '"' || bytes[j] == '\\')
            out += '\\';
        if (static_cast<unsigned char>(bytes[j]) >= 32)
            out += bytes[j];
    }
    return out;
}
struct Adapter
{
    std::unique_ptr<Snapshot> current = std::make_unique<Snapshot>();
    uint32_t version = 0;
    std::map<std::string, uint32_t> handles;
    std::map<uint32_t, int> slots;
    std::map<uint32_t, Request> pending;
    std::string body;
    bool publish(uint64_t serial = 0, const char *status = "")
    {
        std::ostringstream o;
        o << "{\"version\":1,\"session\":" << GetCurrentProcessId() << ",\"generation\":" << version
          << ",\"displays\":[" << body << "],\"overflow\":false,\"ack\":" << serial << ",\"result\":\"" << status
          << "\"}";
        auto data = o.str();
        return md_live_snapshot(reinterpret_cast<const uint8_t *>(data.data()), data.size());
    }
    bool update(const void *data)
    {
        auto &s = *current;
        std::memcpy(&s, data, sizeof s);
        if (s.monitorCount < 0 || s.monitorCount > MaxMonitors || s.physicalDisplayCount < 0 ||
            s.physicalDisplayCount > MaxMonitors || s.ddcInputCount < 0 || s.ddcInputCount > MaxDdcInputs)
            return false;
        std::ostringstream rows;
        std::map<uint32_t, int> next;
        for (int i = 0; i < s.monitorCount + int(s.hasBuiltinDisplay); i++)
        {
            bool builtin = i == s.monitorCount;
            auto &t = s.monitors[builtin ? 0 : i];
            std::string stable =
                builtin ? "builtin"
                        : std::string(t.id, std::find(t.id, std::end(t.id), '\0')) + ":" + text(t.stableKey);
            uint32_t key = handles.emplace(stable, uint32_t(handles.size() + 1)).first->second;
            if (!next.emplace(key, builtin ? MaxMonitors : i).second)
                return false;
            int w = 0, h = 0, mw = 0, mh = 0;
            for (int j = 0; j < s.physicalDisplayCount; j++)
            {
                auto &d = s.physicalDisplays[j];
                if (builtin ? d.isBuiltin : (t.stableKey[0] && !wcsncmp(t.stableKey, d.stableKey, 96)))
                {
                    w = std::max(0L, d.bounds.right - d.bounds.left);
                    h = std::max(0L, d.bounds.bottom - d.bounds.top);
                    mw = int(d.orientedWidthMm);
                    mh = int(d.orientedHeightMm);
                }
            }
            int light =
                builtin ? (s.builtinBrightnessSupported ? s.builtinBrightness : -1) : (t.online ? t.liveLight : -1);
            bool selected = !builtin && i == s.selectedMonitor;
            bool off = !builtin && (disconnected(t) || (selected && s.selectedSoftDisconnected));
            bool smart = !builtin && t.backend == DisplayBackend::Smart;
            std::string channel = builtin                            ? "内置亮度"
                                  : smart                            ? "智能背光"
                                  : t.backend == DisplayBackend::Ddc ? "DDC/CI"
                                                                     : "软件亮度 · Gamma";
            if (i)
                rows << ",";
            rows << std::boolalpha << "{\"key\":" << key << ",\"name\":\""
                 << (builtin ? text(s.builtinDisplayName) : text(t.name)) << "\",\"builtin\":" << builtin
                 << ",\"width\":" << w << ",\"height\":" << h << ",\"hz\":0,\"mmW\":" << mw << ",\"mmH\":" << mh
                 << ",\"channel\":\"" << channel << "\",\"light\":" << std::clamp(light, -1, 100) << ",\"off\":" << off
                 << ",\"canOff\":"
                 << (!builtin && (selected ? s.selectedCanSoftDisconnect : s.physicalDisplayCount >= 2))
                 << ",\"input\":" << (smart ? std::max(0, t.liveInput) : 0)
                 << ",\"writable\":" << (!builtin && t.online) << ",\"ports\":[";
            bool comma = false;
            auto port = [&](uint32_t code, std::string label, int host) {
                if (comma)
                    rows << ",";
                rows << "{\"code\":" << code << ",\"label\":\"" << label << "\",\"host\":" << host << "}";
                comma = true;
            };
            if (smart)
            {
                constexpr int codes[] = {29, 23, 24, 30};
                constexpr const char *names[] = {"DP", "HDMI 1", "HDMI 2", "USB-C"};
                for (int j = 0; j < 4; j++)
                    if (t.supportedInputsMask & (1 << j))
                    {
                        int os = selected ? s.portHostOs[j] : 0;
                        port(codes[j], names[j], os == 1 ? 1 : os == 2 ? 0 : -1);
                    }
            }
            else if (selected && t.supportsDdcInput)
            {
                for (int j = 0; j < s.ddcInputCount; j++)
                {
                    auto &d = s.ddcInputs[j];
                    port((uint32_t(d.vcpOpcode) << 16) | d.code, text(d.label),
                         d.isLocalAnchored  ? 0
                         : d.isPeerAnchored ? 1
                                            : -1);
                }
            }
            rows << "]}";
        }
        if (!version || slots != next)
        {
            ++version;
            pending.clear();
        }
        slots = next;
        body = rows.str();
        bool ok = publish();
        for (auto it = pending.begin(); it != pending.end();)
        {
            const auto &r = it->second;
            int i = slots.at(r.key);
            bool builtin = i == MaxMonitors;
            auto &t = s.monitors[builtin ? 0 : i];
            bool confirmed = (r.op == Light && int(r.value) == (builtin ? s.builtinBrightness : t.liveLight)) ||
                             (r.op == Input && t.backend == DisplayBackend::Smart && int(r.value) == t.liveInput) ||
                             (r.op == Power && disconnected(t) == bool(r.value == 0));
            if (confirmed && publish(r.serial, "ok"))
                it = pending.erase(it);
            else
                ++it;
        }
        return ok;
    }
    void submit(Request r, HWND ui, HWND tray)
    {
        if (!version || r.generation != version || (r.key && !slots.count(r.key)))
        {
            publish(r.serial, "stale");
            return;
        }
        CommandPacket p{};
        p.req = r;
        if (r.key)
        {
            int i = slots.at(r.key);
            p.req.key = i + 1;
            if (i != MaxMonitors)
            {
                auto &t = current->monitors[i];
                std::memcpy(p.id, t.id, sizeof p.id);
                std::memcpy(p.stableKey, t.stableKey, sizeof p.stableKey);
            }
        }
        if (!allowed(p.req, *current))
        {
            publish(r.serial, "denied");
            return;
        }
        COPYDATASTRUCT packet{DisplayCommandId, sizeof p, &p};
        DWORD_PTR result{};
        if (!SendMessageTimeoutW(tray, WM_COPYDATA, reinterpret_cast<WPARAM>(ui), reinterpret_cast<LPARAM>(&packet),
                                 SMTO_ABORTIFHUNG, 1200, &result) ||
            !result)
        {
            publish(r.serial, "denied");
            return;
        }
        if (r.op == Select || r.op == Refresh || r.op == All)
        {
            publish(r.serial, "ok");
            return;
        }
        pending[r.key] = r;
    }
};
} // namespace G3
