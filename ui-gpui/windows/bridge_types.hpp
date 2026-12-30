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

// Both pages project the same input-service handshake. A running process
// alone does not guarantee that this client can use the service.
struct InputServicePresentation
{
    bool access{ false };
    std::string detail;
    std::string actionLabel;
};

struct PortDto
{
    uint32_t code{ 0u };
    std::string label;
    int host{ -1 }; // -1 = unassigned, 0 = Windows, 1 = Mac
};

struct ToolChoiceDto
{
    uint32_t id{ 0u };
    std::string label;
};

struct DisplayToolsDto
{
    std::string address;
    std::string deviceId;
    std::string feedback;
    std::string backend;
    std::string capabilities;
    std::string inches;
    bool ble{ false };
    bool paired{ false };
    bool adb{ false };
    bool scanning{ false };
    bool searching{ false };
    bool busy{ false };
    bool available{ false };
    bool repair{ false };
    bool gamma{ false };
    bool alpha{ false };
    bool peer{ false };
    std::vector<ToolChoiceDto> addresses;
    std::vector<ToolChoiceDto> devices;
    std::vector<ToolChoiceDto> ports;
    std::vector<ToolChoiceDto> candidates;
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
    bool hasTools{ false };
    DisplayToolsDto tools;
};

struct DisplayTargetRef
{
    uint32_t key{ 0u };
    int slotIndex{ -1 };
    std::string stableId;
    std::string monitorId;
    std::string kind{ "display" };
    bool builtin{ false };
    bool online{ false };
    bool off{ false };
    bool smart{ false };
    bool ddc{ false };
};

// One curated desktop mode (Windows: pixel resolution + available refresh rates; hidpi is always false).
struct DisplayModeOptionDto
{
    uint32_t id{ 0u };
    uint32_t w{ 0u };
    uint32_t h{ 0u };
    uint32_t pxW{ 0u };
    uint32_t pxH{ 0u };
    bool hidpi{ false };
    std::vector<uint16_t> rates;
    bool active{ false };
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
    uint16_t rotation{ 0u }; // 0 | 90 | 180 | 270
    bool canRotate{ false };
    std::vector<DisplayModeOptionDto> modes;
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
    std::function<void(JsonWriter&)> hardware;
};

struct CommandResult
{
    // "ok" | "copied" | "software" | "restore" | "refresh" | "blind" |
    // "protected" | "mismatch" | "layoutDenied" | "stale" | "unconfirmed" | "denied"
    std::string status{ "denied" };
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
    // Profile handles are independent of OS monitor slots and the selected display.
    virtual bool SwitchHardwareInput(uint32_t, uint32_t) { return false; }
    virtual bool CancelHardwareInput(uint32_t) { return false; }
    virtual bool SetDisplayPower(int monitorSlot, bool powerOn) = 0;
    virtual bool RefreshDisplays() = 0;
    virtual bool WakeAllDisplays() = 0;

    // G4 display management and tools operations (target is nullptr for global ops with key == 0).
    virtual std::string DispatchDisplayManagementCommand(
        const DisplayTargetRef* target,
        const CommandJson& cmd)
    {
        (void)target;
        (void)cmd;
        return "denied";
    }

    // Reserved M3-Win module command hooks (bool legacy API + rich GPUI result wrappers).
    virtual bool DispatchArrangementCommand(const CommandJson&) { return false; }
    virtual bool DispatchCollaborationCommand(const CommandJson&) { return false; }
    virtual bool DispatchAudioCommand(const CommandJson&) { return false; }
    virtual bool DispatchPreferencesCommand(const CommandJson&) { return false; }

    virtual std::string DispatchArrangementCommandResult(const CommandJson& cmd)
    {
        return DispatchArrangementCommand(cmd) ? "ok" : "denied";
    }
    virtual std::string DispatchCollaborationCommandResult(const CommandJson& cmd)
    {
        return DispatchCollaborationCommand(cmd) ? "ok" : "denied";
    }
    virtual std::string DispatchAudioCommandResult(const CommandJson& cmd)
    {
        return DispatchAudioCommand(cmd) ? "ok" : "denied";
    }
    virtual std::string DispatchPreferencesCommandResult(const CommandJson& cmd)
    {
        return DispatchPreferencesCommand(cmd) ? "ok" : "denied";
    }
};

} // namespace MiDisplay::GpuiIpc
