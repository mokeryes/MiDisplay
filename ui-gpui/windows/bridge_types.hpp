#pragma once

#include "ipc_protocol.hpp"
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace MiDisplay::GpuiIpc
{

enum class SnapshotTrimLevel : uint8_t
{
    Full = 0,
    TrimInactiveTransfers = 1,
    TrimInactiveTransfersAndClipboard = 2,
};

struct PortDto
{
    uint32_t code{ 0u };
    std::string label;
    int host{ -1 }; // -1 = unassigned, 0 = Windows, 1 = Mac
};

struct DisplayDetailDto
{
    std::string kind{ "display" }; // "display" | "virtual" | "offline"
    bool main{ false };
    bool smart{ false };
    bool ddc{ false };
    bool connected{ false };
    std::string status;
    int picture{ -1 };
    bool hdr{ false };
    int dimming{ -1 };
    int contrast{ -1 };
    bool probing{ false };
    bool sync{ false };
    bool multi{ false };
    bool swap{ false };
    bool rebuild{ false };
    std::string phase;
};

struct DisplayDto
{
    std::string stableId;
    int slotIndex{ -1 }; // -1 = builtin display, >= 0 = monitor tab index
    std::string monitorId;
    std::string name;
    bool builtin{ false };
    uint32_t width{ 0u };
    uint32_t height{ 0u };
    uint32_t hz{ 0u };
    uint32_t mmW{ 0u };
    uint32_t mmH{ 0u };
    std::string channel;
    int light{ -1 }; // -1 = unavailable, 0..100
    bool off{ false };
    bool canOff{ false };
    uint32_t input{ 0u };
    bool writable{ false };
    bool online{ false };
    bool isSmart{ false };
    bool supportsDdcInput{ false };
    std::vector<PortDto> ports;
    DisplayDetailDto detail;
};

struct SnapshotBuildInput
{
    uint64_t session{ 0u };
    std::vector<DisplayDto> displays;
    int selectedSlot{ -1 };
    int physicalDisplayCount{ 0 };
    bool overflow{ false };
};

// Optional domain section writers (returns true if entries were trimmed at the requested trim level).
struct SnapshotSections
{
    std::function<bool(JsonWriter&, SnapshotTrimLevel)> collaboration;
    std::function<bool(JsonWriter&, SnapshotTrimLevel)> audio;
    std::function<bool(JsonWriter&, SnapshotTrimLevel)> layout;
    std::function<bool(JsonWriter&, SnapshotTrimLevel)> preferences;
};

struct CommandResult
{
    std::string status{ "denied" }; // "ok" | "denied" | "stale" | "protected"
    uint64_t ack{ 0u };

    bool Accepted() const noexcept { return status == "ok"; }
};

// Abstract host backend decoupling pure C++20 protocol/state logic from Win32 AppState.
class IHostBackend
{
public:
    virtual ~IHostBackend() = default;

    // G3 core display operations
    virtual bool SelectDisplay(int monitorSlot) = 0;
    virtual bool SetBrightness(int monitorSlot, int value) = 0;
    virtual bool SetBuiltinBrightness(int value) = 0;
    virtual bool SwitchInput(int monitorSlot, bool isSmart, uint32_t portCode) = 0;
    virtual bool SetDisplayPower(int monitorSlot, bool powerOn) = 0;
    virtual bool RefreshDisplays() = 0;
    virtual bool WakeAllDisplays() = 0;

    // Reserved M3-Win module command hooks
    virtual bool DispatchArrangementCommand(const CommandJson&) { return false; }
    virtual bool DispatchCollaborationCommand(const CommandJson&) { return false; }
    virtual bool DispatchAudioCommand(const CommandJson&) { return false; }
    virtual bool DispatchPreferencesCommand(const CommandJson&) { return false; }
};

} // namespace MiDisplay::GpuiIpc
