#include "PeerLayout.h"
#include "PeerProtocol.h"
#include "PhysicalTopology.h"
#include "bridge_arrangement.hpp"
#include "bridge_displays.hpp"
#include "display_names.hpp"
#include "ipc_protocol.hpp"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace
{

using namespace MiDisplay::GpuiIpc;

class StrictJsonValidator
{
public:
    explicit StrictJsonValidator(std::string_view input) : s_(input) {}

    bool Validate()
    {
        SkipWs();
        if (!ParseValue(0)) return false;
        SkipWs();
        return pos_ == s_.size();
    }

private:
    void SkipWs()
    {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n'))
        {
            ++pos_;
        }
    }

    bool ParseValue(int depth)
    {
        if (depth > 64 || pos_ >= s_.size()) return false;
        char const c = s_[pos_];
        if (c == '{') return ParseObject(depth + 1);
        if (c == '[') return ParseArray(depth + 1);
        if (c == '"') return ParseString();
        if (c == 't') return Consume("true");
        if (c == 'f') return Consume("false");
        if (c == 'n') return Consume("null");
        if (c == '-' || (c >= '0' && c <= '9')) return ParseNumber();
        return false;
    }

    bool Consume(std::string_view lit)
    {
        if (s_.substr(pos_, lit.size()) != lit) return false;
        pos_ += lit.size();
        return true;
    }

    bool ParseString()
    {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        while (pos_ < s_.size())
        {
            unsigned char const ch = static_cast<unsigned char>(s_[pos_++]);
            if (ch == '"') return true;
            if (ch < 0x20u) return false;
            if (ch == '\\')
            {
                if (pos_ >= s_.size()) return false;
                char const esc = s_[pos_++];
                switch (esc)
                {
                case '"':
                case '\\':
                case '/':
                case 'b':
                case 'f':
                case 'n':
                case 'r':
                case 't':
                    break;
                case 'u':
                    if (pos_ + 4 > s_.size()) return false;
                    for (int i = 0; i < 4; ++i)
                    {
                        if (detail::HexDigit(s_[pos_++]) < 0) return false;
                    }
                    break;
                default:
                    return false;
                }
            }
        }
        return false;
    }

    bool ParseNumber()
    {
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size()) return false;
        if (s_[pos_] == '0')
        {
            ++pos_;
        }
        else if (s_[pos_] >= '1' && s_[pos_] <= '9')
        {
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        else
        {
            return false;
        }
        if (pos_ < s_.size() && s_[pos_] == '.')
        {
            ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return false;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E'))
        {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return false;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        return true;
    }

    bool ParseArray(int depth)
    {
        ++pos_;
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == ']')
        {
            ++pos_;
            return true;
        }
        while (true)
        {
            if (!ParseValue(depth)) return false;
            SkipWs();
            if (pos_ >= s_.size()) return false;
            if (s_[pos_] == ',')
            {
                ++pos_;
                SkipWs();
                continue;
            }
            if (s_[pos_] == ']')
            {
                ++pos_;
                return true;
            }
            return false;
        }
    }

    bool ParseObject(int depth)
    {
        ++pos_;
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == '}')
        {
            ++pos_;
            return true;
        }
        while (true)
        {
            if (!ParseString()) return false;
            SkipWs();
            if (pos_ >= s_.size() || s_[pos_] != ':') return false;
            ++pos_;
            SkipWs();
            if (!ParseValue(depth)) return false;
            SkipWs();
            if (pos_ >= s_.size()) return false;
            if (s_[pos_] == ',')
            {
                ++pos_;
                SkipWs();
                continue;
            }
            if (s_[pos_] == '}')
            {
                ++pos_;
                return true;
            }
            return false;
        }
    }

    std::string_view s_;
    size_t pos_{ 0u };
};

bool ApproxEq(double a, double b, double eps = 1e-6)
{
    return std::abs(a - b) <= eps;
}

uint32_t PackDelta(int16_t dx, int16_t dy)
{
    return (static_cast<uint32_t>(static_cast<uint16_t>(dx)) << 16) |
           static_cast<uint32_t>(static_cast<uint16_t>(dy));
}

CommandJson MakeCmd(std::string_view op, uint32_t key = 0u, uint32_t value = 0u)
{
    CommandJson cmd{};
    cmd.version = kProtocolVersion;
    cmd.session = 1u;
    cmd.generation = 1u;
    cmd.key = key;
    cmd.request = 1u;
    cmd.op = std::string(op);
    cmd.value = value;
    return cmd;
}

struct MockArrangementHost final : IArrangementHost
{
    std::string localHostId{ "win-host" };
    bool peerConnected{ true };
    bool canStartCalibration{ true };
    bool calibrationActive{ false };
    bool calibrationInitiator{ false };
    bool warpEnabled{ false };
    std::string identifyResult{ "ok" };
    bool warpResult{ true };
    bool startResult{ true };
    bool finishResult{ true };
    bool cancelResult{ true };
    bool applyResult{ true };

    int identifyCalls{ 0 };
    int warpCalls{ 0 };
    int startCalls{ 0 };
    int finishCalls{ 0 };
    int cancelCalls{ 0 };
    int applyCalls{ 0 };
    bool lastApplyLocalSystem{ false };
    bool lastBroadcastToPeer{ false };
    std::vector<LayoutPlacementMm> committedLayout;

    int topoMergeCalls{ 0 };
    int topoSplitCalls{ 0 };
    int topoSeparateCalls{ 0 };
    int topoWireCalls{ 0 };
    int topoActivateCalls{ 0 };
    int topoLabelCalls{ 0 };
    int topoAddCalls{ 0 };
    int topoRemoveCalls{ 0 };
    uint32_t lastTopoKey{ 0u };
    uint32_t lastTopoValue{ 0u };
    std::string lastTopoText;
    bool nextActivateProtected{ false };
    bool nextTopoOk{ true };

    std::string IdentifyAllScreens(std::vector<DisplayIdentify::Request> const&) override
    {
        ++identifyCalls;
        return identifyResult;
    }
    bool SetLocalSeamWarp(bool enabled) override
    {
        ++warpCalls;
        if (!warpResult) return false;
        warpEnabled = enabled;
        return true;
    }
    bool StartCalibration() override
    {
        ++startCalls;
        if (!startResult) return false;
        calibrationActive = true;
        calibrationInitiator = true;
        return true;
    }
    bool FinishCalibration() override
    {
        ++finishCalls;
        if (!finishResult) return false;
        calibrationActive = false;
        calibrationInitiator = false;
        return true;
    }
    bool CancelCalibration() override
    {
        ++cancelCalls;
        if (!cancelResult) return false;
        calibrationActive = false;
        calibrationInitiator = false;
        return true;
    }
    bool IsPeerConnected() const override { return peerConnected; }
    std::string LocalHostId() const override { return localHostId; }
    bool CanStartCalibration() const override { return canStartCalibration; }
    bool IsCalibrationActive() const override { return calibrationActive; }
    bool IsCalibrationInitiator() const override { return calibrationInitiator; }
    bool ApplyAndCommitLayout(
        const std::vector<LayoutPlacementMm>& nextLayout,
        bool applyLocalSystem,
        bool broadcastToPeer) override
    {
        ++applyCalls;
        lastApplyLocalSystem = applyLocalSystem;
        lastBroadcastToPeer = broadcastToPeer;
        if (!applyResult) return false;
        committedLayout = nextLayout;
        return true;
    }
    bool TopologyMerge(uint32_t key, uint32_t value) override
    {
        ++topoMergeCalls;
        lastTopoKey = key;
        lastTopoValue = value;
        return nextTopoOk;
    }
    bool TopologySplit(uint32_t monitorId) override
    {
        ++topoSplitCalls;
        lastTopoKey = monitorId;
        return nextTopoOk;
    }
    bool TopologySeparate(uint32_t suspectGroupId) override
    {
        ++topoSeparateCalls;
        lastTopoKey = suspectGroupId;
        return nextTopoOk;
    }
    bool TopologyWire(uint32_t portId, uint32_t hostValue) override
    {
        ++topoWireCalls;
        lastTopoKey = portId;
        lastTopoValue = hostValue;
        return nextTopoOk;
    }
    bool TopologyActivate(uint32_t portId, bool& outProtected) override
    {
        ++topoActivateCalls;
        lastTopoKey = portId;
        if (nextActivateProtected)
        {
            outProtected = true;
            return false;
        }
        outProtected = false;
        return nextTopoOk;
    }
    bool TopologyPortLabel(uint32_t portId, uint32_t presetCode, std::string_view customText) override
    {
        ++topoLabelCalls;
        lastTopoKey = portId;
        lastTopoValue = presetCode;
        lastTopoText = std::string(customText);
        return nextTopoOk;
    }
    bool TopologyPortAdd(uint32_t monitorId, uint32_t presetCode) override
    {
        ++topoAddCalls;
        lastTopoKey = monitorId;
        lastTopoValue = presetCode;
        return nextTopoOk;
    }
    bool TopologyPortRemove(uint32_t portId) override
    {
        ++topoRemoveCalls;
        lastTopoKey = portId;
        return nextTopoOk;
    }
};

std::vector<LayoutPlacementMm> TwoDisplayBase()
{
    return {
        LayoutPlacementMm{ "win:A", "win-host", "Primary", 0u, 0.0, 0.0, 600.0, 300.0 },
        LayoutPlacementMm{ "mac:B", "mac-host", "Secondary", 1u, 600.0, 0.0, 400.0, 200.0 },
    };
}

void TestValidatePlacements()
{
    assert(ValidatePlacements(TwoDisplayBase()));
    assert(ValidatePlacements({}));

    // > 32 tiles rejected
    std::vector<LayoutPlacementMm> tooMany(33u);
    assert(!ValidatePlacements(tooMany));
    tooMany.pop_back();
    assert(ValidatePlacements(tooMany));

    // Boundary coordinates and extents accepted
    LayoutPlacementMm edge{ "id", "win-host", "Edge", 0u, -1000000.0, 1000000.0, 0.0, 100000.0 };
    assert(ValidatePlacements({ edge }));

    // Out-of-bounds and non-finite rejected
    LayoutPlacementMm badX = edge;
    badX.xMm = -1000000.5;
    assert(!ValidatePlacements({ badX }));

    LayoutPlacementMm badY = edge;
    badY.yMm = 1000000.5;
    assert(!ValidatePlacements({ badY }));

    LayoutPlacementMm badW = edge;
    badW.widthMm = -0.1;
    assert(!ValidatePlacements({ badW }));

    LayoutPlacementMm badH = edge;
    badH.heightMm = 100000.1;
    assert(!ValidatePlacements({ badH }));

    LayoutPlacementMm nanP = edge;
    nanP.xMm = std::numeric_limits<double>::quiet_NaN();
    assert(!ValidatePlacements({ nanP }));

    LayoutPlacementMm infP = edge;
    infP.yMm = std::numeric_limits<double>::infinity();
    assert(!ValidatePlacements({ infP }));
}

void TestEdgeAndCenterlineSnapping()
{
    // Anchor: x in [0, 600], y in [0, 300], midX=300, midY=150
    // Moving: w=400, h=200

    // 1. Left-to-right edge snap: moving.x wants n.MaxX() == 600
    {
        auto list = TwoDisplayBase();
        list[1].xMm = 650.0;
        list[1].yMm = 0.0;
        // Move to x=611.9 (within 12.0 mm of 600) -> snaps to 600.0
        assert(TryMovePlacementWithSnap(list, 1u, -38.1, 0.0));
        assert(ApproxEq(list[1].xMm, 600.0));
        assert(ApproxEq(list[1].yMm, 0.0));
    }
    // 2. NO snap at 12.5 mm
    {
        auto list = TwoDisplayBase();
        list[1].xMm = 650.0;
        list[1].yMm = 20.0;
        assert(TryMovePlacementWithSnap(list, 1u, -37.5, 0.0));
        assert(ApproxEq(list[1].xMm, 612.5));
        assert(ApproxEq(list[1].yMm, 20.0));
    }
    // 3. NO snap at exact 12.0 mm (strictly < 12.0)
    {
        auto list = TwoDisplayBase();
        list[1].xMm = 650.0;
        list[1].yMm = 20.0;
        assert(TryMovePlacementWithSnap(list, 1u, -38.0, 0.0));
        assert(ApproxEq(list[1].xMm, 612.0));
    }
    // 4. Right-to-left edge snap: moving.MaxX wants n.xMm (x = -400)
    {
        auto list = TwoDisplayBase();
        list[1].xMm = -450.0;
        list[1].yMm = 0.0;
        // Target x = -411.5 (11.5 mm left of -400) -> snaps to -400.0
        assert(TryMovePlacementWithSnap(list, 1u, 38.5, 0.0));
        assert(ApproxEq(list[1].xMm, -400.0));
    }
    // 5. Left-to-left edge snap (placed above anchor): moving.x wants n.xMm == 0
    {
        auto list = TwoDisplayBase();
        list[1].xMm = 50.0;
        list[1].yMm = -200.0;
        // Move to x=11.0 (within 12 mm of 0) -> snaps to 0.0
        assert(TryMovePlacementWithSnap(list, 1u, -39.0, 0.0));
        assert(ApproxEq(list[1].xMm, 0.0));
        assert(ApproxEq(list[1].yMm, -200.0));
    }
    // 6. Right-to-right edge snap (placed below anchor): moving.MaxX wants n.MaxX == 600 (x = 200)
    {
        auto list = TwoDisplayBase();
        list[1].xMm = 180.0;
        list[1].yMm = 300.0;
        // Move to x=189.0 (11 mm from 200) -> snaps to 200.0
        assert(TryMovePlacementWithSnap(list, 1u, 9.0, 0.0));
        assert(ApproxEq(list[1].xMm, 200.0));
        assert(ApproxEq(list[1].yMm, 300.0));
    }
    // 7. Horizontal centerline snap (placed above anchor): n.MidX() - d.w/2 = 300 - 200 = 100
    {
        auto list = TwoDisplayBase();
        list[1].xMm = 90.0;
        list[1].yMm = -200.0;
        // Move to x=110.5 (10.5 mm from 100) -> snaps to 100.0
        assert(TryMovePlacementWithSnap(list, 1u, 20.5, 0.0));
        assert(ApproxEq(list[1].xMm, 100.0));
        assert(ApproxEq(list[1].yMm, -200.0));
    }
    // 8. Vertical centerline snap (placed right of anchor): n.MidY() - d.h/2 = 150 - 100 = 50
    {
        auto list = TwoDisplayBase();
        list[1].xMm = 600.0;
        list[1].yMm = 30.0;
        // Move to y=61.0 (11 mm from 50) -> snaps to 50.0
        assert(TryMovePlacementWithSnap(list, 1u, 0.0, 31.0));
        assert(ApproxEq(list[1].xMm, 600.0));
        assert(ApproxEq(list[1].yMm, 50.0));
    }
    // 9. Vertical bottom-to-top snap & top-to-bottom snap
    {
        auto list = TwoDisplayBase();
        list[1].xMm = 0.0;
        list[1].yMm = -230.0;
        // Move to y=-211.0 (11 mm from -200) -> snaps to -200.0
        assert(TryMovePlacementWithSnap(list, 1u, 0.0, 19.0));
        assert(ApproxEq(list[1].yMm, -200.0));

        // Now placed below anchor at y=350, move to y=311 -> snaps to 300
        list[1].yMm = 350.0;
        assert(TryMovePlacementWithSnap(list, 1u, 0.0, -39.0));
        assert(ApproxEq(list[1].yMm, 300.0));
    }
}

void TestOverlapRejectionAndControllerUndo()
{
    ArrangementController ctrl;
    MockArrangementHost host;
    const auto base = TwoDisplayBase();

    auto dto0 = ctrl.SyncFromHost(base, true, true, false, false, true);
    assert(dto0.tiles.size() == 2u);
    assert(dto0.warp && dto0.recommended && dto0.available && !dto0.undo);
    assert(dto0.tiles[0].id != 0u && dto0.tiles[1].id != 0u && dto0.tiles[0].id != dto0.tiles[1].id);
    const uint32_t secondId = dto0.tiles[1].id;

    // Overlap > 0.01 mm on both axes rejected (move tile 1 left by 20 mm, far past 12 mm snap)
    assert(ctrl.HandleCommand(MakeCmd("layout.move", secondId, PackDelta(-20, 0)), host) == "layoutDenied");
    assert(host.applyCalls == 0);
    assert(ctrl.Placements() == base);
    assert(!ctrl.CanUndo());

    // Overlap exactly 0.01 mm allowed, 0.02 mm rejected via pure helper
    {
        auto okEdge = base;
        assert(TryMovePlacementWithSnap(okEdge, 1u, -0.01, 0.0, /*snap=*/0.0));
        assert(ApproxEq(okEdge[1].xMm, 599.99));

        auto badEdge = base;
        assert(!TryMovePlacementWithSnap(badEdge, 1u, -0.02, 0.0, /*snap=*/0.0));
        assert(badEdge == base); // unmutated
    }

    // Touching edge (0.0 mm overlap) after move is allowed & pushes single-step undo
    assert(ctrl.HandleCommand(MakeCmd("layout.move", secondId, PackDelta(0, 50)), host) == "ok");
    assert(host.applyCalls == 1);
    assert(!host.lastApplyLocalSystem); // only remote display moved
    assert(host.lastBroadcastToPeer);
    assert(ApproxEq(ctrl.Placements()[1].yMm, 50.0));
    assert(ctrl.CanUndo());

    auto dtoMoved = ctrl.SyncFromHost(ctrl.Placements(), true, true, false, false, true);
    assert(dtoMoved.undo);
    assert(dtoMoved.tiles[1].y == 50);

    // Undo restores exact previous coordinates and clears undo flag
    assert(ctrl.HandleCommand(MakeCmd("layout.undo"), host) == "ok");
    assert(host.applyCalls == 2);
    assert(ctrl.Placements() == base);
    assert(!ctrl.CanUndo());
    auto dtoUndone = ctrl.SyncFromHost(ctrl.Placements(), true, true, false, false, true);
    assert(!dtoUndone.undo);

    // Second undo denied because stack is single-step
    assert(ctrl.HandleCommand(MakeCmd("layout.undo"), host) == "layoutDenied");

    // Host apply failure returns "layoutDenied" and leaves state + undo untouched
    assert(ctrl.HandleCommand(MakeCmd("layout.move", secondId, PackDelta(30, 40)), host) == "ok");
    assert(ctrl.CanUndo());
    const auto beforeFail = ctrl.Placements();
    host.applyResult = false;
    assert(ctrl.HandleCommand(MakeCmd("layout.move", secondId, PackDelta(50, 0)), host) == "layoutDenied");
    assert(ctrl.Placements() == beforeFail);
    assert(ctrl.CanUndo());
    assert(ctrl.HandleCommand(MakeCmd("layout.undo"), host) == "layoutDenied");
    assert(ctrl.Placements() == beforeFail);
    assert(ctrl.CanUndo());
    host.applyResult = true;

    // External layout mutation invalidates undo stack and rotates tile IDs
    auto external = beforeFail;
    external[1].xMm += 100.0;
    auto dtoExternal = ctrl.SyncFromHost(external, false, false, false, false, true);
    assert(!dtoExternal.undo);
    assert(!ctrl.CanUndo());
    assert(dtoExternal.tiles[1].id != secondId);
    assert(ctrl.HandleCommand(MakeCmd("layout.undo"), host) == "layoutDenied");

    // Moving a non-existent tile ID denied
    assert(ctrl.HandleCommand(MakeCmd("layout.move", 999999u, PackDelta(20, 0)), host) == "layoutDenied");

    // Peer disconnected rejects moving when remote displays exist
    host.peerConnected = false;
    assert(ctrl.HandleCommand(MakeCmd("layout.move", dtoExternal.tiles[1].id, PackDelta(20, 0)), host) == "layoutDenied");

    // Local-only multi-display triggers applyLocalSystem=true when moved, works while peer disconnected
    std::vector<LayoutPlacementMm> localOnly = {
        LayoutPlacementMm{ "win:1", "win-host", "Left", 0u, 0.0, 0.0, 600.0, 340.0 },
        LayoutPlacementMm{ "win:2", "win-host", "Right", 0u, 600.0, 0.0, 600.0, 340.0 },
    };
    auto dtoLocal = ctrl.SyncFromHost(localOnly, false, false, false, false, true);
    assert(ctrl.HandleCommand(MakeCmd("layout.move", dtoLocal.tiles[1].id, PackDelta(40, 0)), host) == "ok");
    assert(host.lastApplyLocalSystem);
    assert(!host.lastBroadcastToPeer);

    // No-op move returns "ok" without touching host or undo
    assert(ctrl.HandleCommand(MakeCmd("layout.move", dtoLocal.tiles[1].id, PackDelta(0, 0)), host) == "ok");
}

void TestCalibrationGuardsAndMiscCommands()
{
    ArrangementController ctrl;
    MockArrangementHost host;
    auto dto = ctrl.SyncFromHost(TwoDisplayBase(), false, false, false, false, true);
    const uint32_t secondId = dto.tiles[1].id;

    // Identify & warp
    assert(ctrl.HandleCommand(MakeCmd("layout.identify"), host) == "ok");
    assert(host.identifyCalls == 1);
    host.identifyResult = "denied";
    assert(ctrl.HandleCommand(MakeCmd("layout.identify"), host) == "denied");
    host.identifyResult = "ok";

    assert(ctrl.HandleCommand(MakeCmd("layout.warp", 0u, 1u), host) == "ok");
    assert(host.warpEnabled);
    assert(ctrl.HandleCommand(MakeCmd("layout.warp", 0u, 0u), host) == "ok");
    assert(!host.warpEnabled);
    assert(ctrl.HandleCommand(MakeCmd("layout.warp", 0u, 2u), host) == "denied");

    // Start refused if !canStartCalibration
    host.canStartCalibration = false;
    assert(ctrl.HandleCommand(MakeCmd("layout.start"), host) == "denied");
    assert(host.startCalls == 0);

    // Finish/cancel refused when inactive
    assert(ctrl.HandleCommand(MakeCmd("layout.finish"), host) == "denied");
    assert(ctrl.HandleCommand(MakeCmd("layout.cancel"), host) == "denied");

    // Start succeeds, then move/undo/start blocked while active
    host.canStartCalibration = true;
    assert(ctrl.HandleCommand(MakeCmd("layout.start"), host) == "ok");
    assert(host.calibrationActive && host.calibrationInitiator);
    assert(ctrl.HandleCommand(MakeCmd("layout.start"), host) == "denied");
    assert(ctrl.HandleCommand(MakeCmd("layout.move", secondId, PackDelta(50, 0)), host) == "layoutDenied");
    assert(ctrl.HandleCommand(MakeCmd("layout.undo"), host) == "layoutDenied");

    // Non-initiator cannot finish or cancel
    host.calibrationInitiator = false;
    assert(ctrl.HandleCommand(MakeCmd("layout.finish"), host) == "denied");
    assert(ctrl.HandleCommand(MakeCmd("layout.cancel"), host) == "denied");

    // Initiator can cancel and finish
    host.calibrationInitiator = true;
    assert(ctrl.HandleCommand(MakeCmd("layout.cancel"), host) == "ok");
    assert(!host.calibrationActive && host.cancelCalls == 1);

    assert(ctrl.HandleCommand(MakeCmd("layout.start"), host) == "ok");
    assert(ctrl.HandleCommand(MakeCmd("layout.finish"), host) == "ok");
    assert(!host.calibrationActive && host.finishCalls == 1);

    // Unknown op
    assert(ctrl.HandleCommand(MakeCmd("layout.unknown"), host) == "denied");
}

void TestSerializeArrangementSectionMatchesRustSchema()
{
    ArrangementController ctrl;
    // 70-char multibyte UTF-8 name must truncate safely to 64 code points without splitting UTF-8
    std::string longUtf8Name;
    for (int i = 0; i < 70; ++i)
    {
        longUtf8Name.append("屏");
    }
    std::vector<LayoutPlacementMm> list = {
        LayoutPlacementMm{ "win:A", "win-host", longUtf8Name, 0u, -600.4, 29.6, 600.2, 337.7 },
        LayoutPlacementMm{ "mac:B", "mac-host", "Mac \"Pro\"\nStudio", 1u, 0.4, 0.0, 0.1, 0.2 },
    };
    auto dto = ctrl.SyncFromHost(list, true, true, false, false, true);
    assert(dto.tiles.size() == 2u);
    assert(dto.tiles[0].name.size() == 64u * 3u); // 64 CJK code points
    assert(dto.tiles[0].x == -600);
    assert(dto.tiles[0].y == 30);
    assert(dto.tiles[0].w == 600);
    assert(dto.tiles[0].h == 338);
    assert(dto.tiles[1].w == 1 && dto.tiles[1].h == 1); // clamped min 1

    JsonWriter w;
    bool const truncated = SerializeArrangementSection(w, dto);
    assert(!truncated);
    std::string const json = w.Take();
    assert(StrictJsonValidator(json).Validate());
    assert(json.find(R"("tiles":[)") != std::string::npos);
    assert(json.find(R"("host":0,"x":-600,"y":30,"w":600,"h":338)") != std::string::npos);
    const std::string_view expectedMacTile = R"("name":"Mac \"Pro\"\nStudio","host":1,"x":0,"y":0,"w":1,"h":1)";
    assert(json.find(expectedMacTile) != std::string::npos);
    assert(json.find(R"("warp":true,"recommended":true,"active":false,"initiator":false,"available":true,"undo":false)") != std::string::npos);

    // Invalid incoming layout clears tiles and forces available=false
    std::vector<LayoutPlacementMm> invalid(33u);
    auto dtoInvalid = ctrl.SyncFromHost(invalid, false, false, false, false, true);
    assert(dtoInvalid.tiles.empty());
    assert(!dtoInvalid.available);
    assert(!dtoInvalid.undo);
}

void TestPeerProtocolEdidAndPhysicalTopologyRoundTrip()
{
    // 1. PeerDisplayDescriptor backward compatibility (0 / empty omitted)
    PeerProtocol::PeerDisplayDescriptor legacy{};
    legacy.displayKey = "disp-legacy";
    legacy.name = "Legacy";
    legacy.pnpId = "DELA1B2";
    auto legacyJson = PeerProtocol::Json::Stringify(PeerProtocol::ToJson(legacy));
    assert(StrictJsonValidator(legacyJson).Validate());
    assert(legacyJson.find("manufactureWeek") == std::string::npos);
    assert(legacyJson.find("manufactureYear") == std::string::npos);
    assert(legacyJson.find("transportFamily") == std::string::npos);
    auto parsedLegacyVal = PeerProtocol::Json::Parse(legacyJson);
    assert(parsedLegacyVal.has_value());
    auto parsedLegacy = PeerProtocol::ParsePeerDisplayDescriptor(*parsedLegacyVal);
    assert(parsedLegacy.has_value());
    assert(parsedLegacy->manufactureWeek == 0);
    assert(parsedLegacy->manufactureYear == 0);
    assert(parsedLegacy->transportFamily.empty());
    assert(parsedLegacy->refreshRateHz == 0);
    assert(legacyJson.find("refreshRateHz") == std::string::npos);

    // Negative refreshRateHz must be omitted on encode and clamped to 0 on decode
    PeerProtocol::PeerDisplayDescriptor negHz = legacy;
    negHz.refreshRateHz = -60;
    auto negHzJson = PeerProtocol::Json::Stringify(PeerProtocol::ToJson(negHz));
    assert(negHzJson.find("refreshRateHz") == std::string::npos);
    auto negParsedVal = PeerProtocol::Json::Parse(R"({"displayKey":"k","name":"n","refreshRateHz":-120})");
    assert(negParsedVal.has_value());
    auto negParsed = PeerProtocol::ParsePeerDisplayDescriptor(*negParsedVal);
    assert(negParsed.has_value() && negParsed->refreshRateHz == 0);
    auto zeroParsedVal = PeerProtocol::Json::Parse(R"({"displayKey":"k","name":"n","refreshRateHz":0})");
    assert(zeroParsedVal.has_value());
    auto zeroParsed = PeerProtocol::ParsePeerDisplayDescriptor(*zeroParsedVal);
    assert(zeroParsed.has_value() && zeroParsed->refreshRateHz == 0);

    // 2. PeerDisplayDescriptor with EDID week/year/transportFamily/refreshRateHz normalized
    PeerProtocol::PeerDisplayDescriptor full = legacy;
    full.manufactureWeek = 19;
    full.manufactureYear = 2025;
    full.transportFamily = "DisplayPort";
    full.refreshRateHz = 160;
    auto fullJson = PeerProtocol::Json::Stringify(PeerProtocol::ToJson(full));
    assert(fullJson.find(R"("manufactureWeek":19)") != std::string::npos);
    assert(fullJson.find(R"("manufactureYear":2025)") != std::string::npos);
    assert(fullJson.find(R"("transportFamily":"dp")") != std::string::npos);
    assert(fullJson.find(R"("refreshRateHz":160)") != std::string::npos);
    auto parsedFullVal = PeerProtocol::Json::Parse(fullJson);
    assert(parsedFullVal.has_value());
    auto parsedFull = PeerProtocol::ParsePeerDisplayDescriptor(*parsedFullVal);
    assert(parsedFull.has_value());
    assert(parsedFull->manufactureWeek == 19);
    assert(parsedFull->manufactureYear == 2025);
    assert(parsedFull->transportFamily == "dp");
    assert(parsedFull->refreshRateHz == 160);

    // 3. UnifiedWorkspaceLayout & PeerLinkConfig omit empty physicalTopology, round-trip non-empty
    PeerProtocol::UnifiedWorkspaceLayout emptyLayout{};
    emptyLayout.updatedAtMs = 1000;
    emptyLayout.updatedByHostId = "win-1";
    auto emptyLayoutJson = PeerProtocol::SerializeUnifiedWorkspaceLayout(emptyLayout);
    assert(emptyLayoutJson.find("physicalTopology") == std::string::npos);

    PeerProtocol::PhysicalTopologyConfig topoCfg{};
    topoCfg.revision = 4;
    topoCfg.updatedAtMs = 1730000000000LL;
    topoCfg.originHostId = "win-1";
    PeerProtocol::PhysicalMergedGroup grp{};
    grp.groupId = "grp-1";
    grp.endpointKeys = { "mac-1|d1", "win-1|d2" };
    grp.activePortId = "port-1";
    PeerProtocol::PhysicalPortEntry p1{};
    p1.portId = "port-1";
    p1.kind = "dp";
    p1.label = "DP 1";
    p1.hostId = "win-1";
    p1.endpointKey = "win-1|d2";
    p1.confirmed = true;
    p1.detected = true;
    grp.ports.push_back(p1);
    topoCfg.mergedGroups.push_back(grp);
    topoCfg.splitPairs = { "win-1|b+mac-1|a" };

    PeerProtocol::UnifiedWorkspaceLayout layoutWithTopo = emptyLayout;
    layoutWithTopo.physicalTopology = topoCfg;
    auto layoutJson = PeerProtocol::SerializeUnifiedWorkspaceLayout(layoutWithTopo);
    assert(StrictJsonValidator(layoutJson).Validate());
    assert(layoutJson.find(R"("physicalTopology":{)") != std::string::npos);
    auto parsedLayout = PeerProtocol::ParseUnifiedWorkspaceLayout(layoutJson);
    assert(parsedLayout.has_value() && parsedLayout->physicalTopology.has_value());
    assert(*parsedLayout->physicalTopology == topoCfg);

    PeerProtocol::PeerLinkConfig cfg{};
    cfg.localHostId = "win-1";
    auto cfgEmptyJson = PeerProtocol::SerializePeerLinkConfig(cfg);
    assert(cfgEmptyJson.find("physicalTopology") == std::string::npos);

    cfg.physicalTopology = topoCfg;
    auto cfgFullJson = PeerProtocol::SerializePeerLinkConfig(cfg);
    assert(StrictJsonValidator(cfgFullJson).Validate());
    assert(cfgFullJson.find(R"("physicalTopology":{)") != std::string::npos);
    auto parsedCfg = PeerProtocol::ParsePeerLinkConfig(cfgFullJson);
    assert(parsedCfg.has_value() && parsedCfg->physicalTopology.has_value());
    assert(*parsedCfg->physicalTopology == topoCfg);
}

void TestPhysicalTopologyEngineAndPeerLayoutDedup()
{
    auto makeDesc = [](
        std::string key,
        std::string name,
        std::string pnp,
        uint32_t serial,
        int week,
        int year,
        std::string transport,
        double wMm,
        double hMm,
        int pxW,
        int pxH,
        bool active = true,
        bool builtin = false)
    {
        PeerProtocol::PeerDisplayDescriptor d{};
        d.displayKey = std::move(key);
        d.name = std::move(name);
        d.pnpId = std::move(pnp);
        d.serialNumber = serial;
        d.manufactureWeek = week;
        d.manufactureYear = year;
        d.transportFamily = std::move(transport);
        d.orientedWidthMm = wMm;
        d.orientedHeightMm = hMm;
        d.boundsW = static_cast<double>(pxW);
        d.boundsH = static_cast<double>(pxH);
        d.pixelWidth = pxW;
        d.pixelHeight = pxH;
        d.isActive = active;
        d.isBuiltin = builtin;
        return d;
    };

    // 1. Suspected-duplicate heuristic + orientation & mm tie-breaker
    PeerProtocol::PeerHostTopology winTopo{};
    winTopo.hostId = "win-1";
    winTopo.hostName = "Windows PC";
    winTopo.os = "windows";
    winTopo.displays = {
        makeDesc("w-port", "Mi Portrait", "xmi27b3", 0, 19, 2025, "hdmi", 336, 597, 2160, 3840, true, false),
        makeDesc("w-land", "Mi Landscape", "XMI27B3", 0, 19, 2025, "hdmi", 597, 336, 3840, 2160, true, false),
        makeDesc("w-builtin", "Laptop", "BOE0123", 0, 19, 2025, "dp", 302, 196, 2560, 1600, true, true),
    };

    PeerProtocol::PeerHostTopology macTopo{};
    macTopo.hostId = "mac-1";
    macTopo.hostName = "MacBook";
    macTopo.os = "macos";
    macTopo.displays = {
        makeDesc("m-port", "Mi Portrait", "XMI27B3", 0, 19, 2025, "dp", 336, 597, 2160, 3840, true, false),
        makeDesc("m-land", "Mi Landscape", "XMI27B3", 0, 19, 2025, "dp", 597, 336, 3840, 2160, true, false),
    };

    PeerProtocol::PhysicalTopologyConfig cfg{};
    auto resolved = PhysicalTopology::ResolvePhysicalTopology(
        winTopo, macTopo, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, cfg, "windows");
    assert(resolved.hosts.size() == 2u);
    assert(resolved.hosts[0].id == 0u && resolved.hosts[0].local && resolved.hosts[0].online);
    assert(resolved.hosts[1].id == 1u && !resolved.hosts[1].local && resolved.hosts[1].online);
    assert(resolved.suspectCount == 2u);

    // Portrait pair must match portrait-to-portrait, landscape-to-landscape
    uint32_t wPortGrp = 0u, mPortGrp = 0u, wLandGrp = 0u, mLandGrp = 0u;
    for (auto const& m : resolved.monitors)
    {
        if (m.stableKey == "ep:win-1|w-port") { wPortGrp = m.suspectGroup; assert(m.suspectHint == "同型号 · 2025W19 · DP/HDMI"); }
        if (m.stableKey == "ep:mac-1|m-port") mPortGrp = m.suspectGroup;
        if (m.stableKey == "ep:win-1|w-land") wLandGrp = m.suspectGroup;
        if (m.stableKey == "ep:mac-1|m-land") mLandGrp = m.suspectGroup;
        if (m.builtin) assert(m.suspectGroup == 0u);
    }
    assert(wPortGrp > 0u && wPortGrp == mPortGrp);
    assert(wLandGrp > 0u && wLandGrp == mLandGrp);
    assert(wPortGrp != wLandGrp);

    // 2. Merge suspect group -> wire -> portLabel -> portAdd -> portRemove -> activate -> split
    auto mergedCfgOpt = PhysicalTopology::MergeSuspectGroup(wPortGrp, cfg, resolved, "win-1", 1000);
    assert(mergedCfgOpt.has_value());
    assert(mergedCfgOpt->revision == 1u);
    assert(mergedCfgOpt->mergedGroups.size() == 1u);

    auto resolvedMerged = PhysicalTopology::ResolvePhysicalTopology(
        winTopo, macTopo, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, *mergedCfgOpt, "windows");
    assert(resolvedMerged.suspectCount == 1u);
    const auto& mergedMon = resolvedMerged.monitors[0];
    assert(mergedMon.merged && mergedMon.ports.size() == 2u);

    // Add manual USB-C port, relabel it, wire it to Mac (1), unwire it (0xFFFF), remove it
    auto addedOpt = PhysicalTopology::AddManualPort(mergedMon.stableKey, 3u, *mergedCfgOpt, resolvedMerged, "win-1", 2000);
    assert(addedOpt.has_value() && addedOpt->revision == 2u);
    auto resAdded = PhysicalTopology::ResolvePhysicalTopology(
        winTopo, macTopo, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, *addedOpt, "windows");
    assert(resAdded.monitors[0].ports.size() == 3u);
    std::string manualPortId;
    std::string detectedPortId;
    std::string macPortId;
    for (auto const& p : resAdded.monitors[0].ports)
    {
        if (!p.detected) manualPortId = p.portId;
        else
        {
            detectedPortId = p.portId;
            if (p.host == 1) macPortId = p.portId;
        }
    }
    assert(!manualPortId.empty() && !detectedPortId.empty() && !macPortId.empty());

    // Cannot remove detected port
    assert(!PhysicalTopology::RemoveManualPort(resAdded.monitors[0].stableKey, detectedPortId, *addedOpt, resAdded, "win-1", 2100).has_value());

    // Relabel & wire & unwire & remove manual port
    auto labeledOpt = PhysicalTopology::SetPortLabel(resAdded.monitors[0].stableKey, manualPortId, "USB-C Dock", *addedOpt, resAdded, "win-1", 2200);
    assert(labeledOpt.has_value());
    auto resLabeled = PhysicalTopology::ResolvePhysicalTopology(
        winTopo, macTopo, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, *labeledOpt, "windows");
    auto wiredOpt = PhysicalTopology::WirePort(resLabeled.monitors[0].stableKey, manualPortId, 1u, *labeledOpt, resLabeled, "win-1", 2300);
    assert(wiredOpt.has_value());
    auto resWired = PhysicalTopology::ResolvePhysicalTopology(
        winTopo, macTopo, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, *wiredOpt, "windows");
    for (auto const& p : resWired.monitors[0].ports)
    {
        if (p.portId == manualPortId) assert(p.label == "USB-C Dock" && p.host == 1 && p.confirmed);
    }
    auto unwiredOpt = PhysicalTopology::WirePort(resWired.monitors[0].stableKey, manualPortId, PhysicalTopology::kUnwireHostValue, *wiredOpt, resWired, "win-1", 2400);
    assert(unwiredOpt.has_value());
    auto resUnwired = PhysicalTopology::ResolvePhysicalTopology(
        winTopo, macTopo, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, *unwiredOpt, "windows");
    auto removedOpt = PhysicalTopology::RemoveManualPort(resUnwired.monitors[0].stableKey, manualPortId, *unwiredOpt, resUnwired, "win-1", 2500);
    assert(removedOpt.has_value());

    // 3. ActivatePort -> macPortId -> ComputeActivePortOsActions disconnects local w-port, PeerLayout dedup keeps mac m-port!
    auto resBeforeAct = PhysicalTopology::ResolvePhysicalTopology(
        winTopo, macTopo, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, *removedOpt, "windows");
    auto actOpt = PhysicalTopology::ActivatePort(resBeforeAct.monitors[0].stableKey, macPortId, *removedOpt, resBeforeAct, "win-1", 2600);
    assert(actOpt.has_value());
    auto osActions = PhysicalTopology::ComputeActivePortOsActions(
        *removedOpt, actOpt->config, "win-1", winTopo, actOpt->materializedGroup->groupId);
    assert(osActions.reconnectDisplayKeys.empty());
    assert(osActions.disconnectDisplayKeys.size() == 1u && osActions.disconnectDisplayKeys[0] == "w-port");

    // PeerLayout merged-group dedup prefers activePortId (mac m-port), and filters !isActive displays out of spatial layout
    winTopo.displays[0].isActive = true; // Even before OS soft-disconnect completes, activePortId prefers mac m-port!
    auto unified = PeerLayout::SynthesizeOrMergeUnifiedLayout(
        std::nullopt, winTopo, macTopo, 2600, true, nullptr, &actOpt->config);
    bool hasWinPort = false, hasMacPort = false;
    for (auto const& d : unified.displays)
    {
        if (d.hostId == "win-1" && d.displayKey == "w-port") hasWinPort = true;
        if (d.hostId == "mac-1" && d.displayKey == "m-port") hasMacPort = true;
    }
    assert(!hasWinPort && hasMacPort);

    // When w-port is marked !isActive, ComputeActivePortOsActions on switching back to Windows reconnects w-port,
    // and spatial layout excludes !isActive displays.
    winTopo.displays[0].isActive = false;
    auto unifiedInactive = PeerLayout::SynthesizeOrMergeUnifiedLayout(
        std::nullopt, winTopo, std::nullopt, 2700, true, nullptr, nullptr);
    for (auto const& d : unifiedInactive.displays)
    {
        assert(d.displayKey != "w-port");
    }

    // 4. SplitGroup on a non-hard-match suspected pair does NOT add splitPairs (and erases any stale ones);
    //    both monitors immediately return to the dashed suspect prompt so user can re-choose.
    //    SeparateSuspectGroup populates splitPairs and dismisses only that suspect group.
    auto resAfterAct = PhysicalTopology::ResolvePhysicalTopology(
        winTopo, macTopo, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, actOpt->config, "windows");
    assert(!resAfterAct.monitors[0].isHardMatch);
    PeerProtocol::PhysicalTopologyConfig cfgWithStaleSplit = actOpt->config;
    cfgWithStaleSplit.splitPairs.push_back(PhysicalTopology::CanonicalSplitPairKey("win-1|w-port", "mac-1|m-port"));
    auto splitOpt = PhysicalTopology::SplitGroup(resAfterAct.monitors[0].stableKey, cfgWithStaleSplit, resAfterAct, "win-1", 2800);
    assert(splitOpt.has_value());
    assert(!PhysicalTopology::ContainsSplitPair(*splitOpt, "win-1|w-port", "mac-1|m-port"));
    assert(splitOpt->splitPairs.empty());
    auto resAfterSplit = PhysicalTopology::ResolvePhysicalTopology(
        winTopo, macTopo, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, *splitOpt, "windows");
    assert(resAfterSplit.suspectCount == 2u); // Both portrait and landscape pairs are suspected again

    uint32_t restoredPortGrp = 0u;
    uint32_t remainingLandGrp = 0u;
    for (auto const& m : resAfterSplit.monitors)
    {
        if (m.stableKey == "ep:win-1|w-port") restoredPortGrp = m.suspectGroup;
        if (m.stableKey == "ep:win-1|w-land") remainingLandGrp = m.suspectGroup;
    }
    assert(restoredPortGrp > 0u && remainingLandGrp > 0u && restoredPortGrp != remainingLandGrp);
    assert(!PhysicalTopology::SeparateSuspectGroup(0u, *splitOpt, resAfterSplit, "win-1", 2850).has_value());
    auto sepOpt = PhysicalTopology::SeparateSuspectGroup(restoredPortGrp, *splitOpt, resAfterSplit, "win-1", 2900);
    assert(sepOpt.has_value());
    assert(PhysicalTopology::ContainsSplitPair(*sepOpt, "win-1|w-port", "mac-1|m-port"));
    auto resAfterSep = PhysicalTopology::ResolvePhysicalTopology(
        winTopo, macTopo, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, *sepOpt, "windows");
    assert(resAfterSep.suspectCount == 1u); // Only landscape pair remains suspected
    uint32_t secondSuspectGrp = 0u;
    for (auto const& m : resAfterSep.monitors)
    {
        if (m.stableKey == "ep:win-1|w-land") secondSuspectGrp = m.suspectGroup;
    }
    assert(secondSuspectGrp == 1u);

    // 4a. SeparateSuspectGroup on 2 independent suspect groups (distinct PNP/week):
    //     separating group 1 leaves group 2 intact (suspectCount == 1); separating group 2 yields suspectCount == 0.
    {
        PeerProtocol::PeerHostTopology indWin{};
        indWin.hostId = "win-1";
        indWin.hostName = "Windows PC";
        indWin.os = "windows";
        indWin.displays = {
            makeDesc("w-a", "Monitor A", "XMI27B3", 0, 19, 2025, "hdmi", 597, 336, 3840, 2160, true, false),
            makeDesc("w-b", "Monitor B", "DEL4099", 0, 12, 2024, "hdmi", 698, 393, 3840, 2160, true, false),
        };
        PeerProtocol::PeerHostTopology indMac{};
        indMac.hostId = "mac-1";
        indMac.hostName = "MacBook";
        indMac.os = "macos";
        indMac.displays = {
            makeDesc("m-a", "Monitor A", "XMI27B3", 0, 19, 2025, "dp", 597, 336, 3840, 2160, true, false),
            makeDesc("m-b", "Monitor B", "DEL4099", 0, 12, 2024, "dp", 698, 393, 3840, 2160, true, false),
        };
        PeerProtocol::PhysicalTopologyConfig indCfg{};
        auto r0 = PhysicalTopology::ResolvePhysicalTopology(
            indWin, indMac, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, indCfg, "windows");
        assert(r0.suspectCount == 2u);
        uint32_t grpA = 0u, grpB = 0u;
        for (auto const& m : r0.monitors)
        {
            if (m.stableKey == "ep:win-1|w-a") grpA = m.suspectGroup;
            if (m.stableKey == "ep:win-1|w-b") grpB = m.suspectGroup;
        }
        assert(grpA > 0u && grpB > 0u && grpA != grpB);

        auto c1 = PhysicalTopology::SeparateSuspectGroup(grpA, indCfg, r0, "win-1", 2910);
        assert(c1.has_value());
        assert(PhysicalTopology::ContainsSplitPair(*c1, "win-1|w-a", "mac-1|m-a"));
        auto r1 = PhysicalTopology::ResolvePhysicalTopology(
            indWin, indMac, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, *c1, "windows");
        assert(r1.suspectCount == 1u);
        uint32_t remB = 0u;
        for (auto const& m : r1.monitors)
        {
            if (m.stableKey == "ep:win-1|w-a" || m.stableKey == "ep:mac-1|m-a") assert(m.suspectGroup == 0u);
            if (m.stableKey == "ep:win-1|w-b") remB = m.suspectGroup;
        }
        assert(remB == 1u);

        auto c2 = PhysicalTopology::SeparateSuspectGroup(remB, *c1, r1, "win-1", 2920);
        assert(c2.has_value());
        assert(PhysicalTopology::ContainsSplitPair(*c2, "win-1|w-b", "mac-1|m-b"));
        auto r2 = PhysicalTopology::ResolvePhysicalTopology(
            indWin, indMac, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, *c2, "windows");
        assert(r2.suspectCount == 0u);
    }

    // 4b. SplitGroup on a hard-confirmed match (same pnp + non-zero serialNumber, both unmaterialized "hard:"
    //     and materialized "grp:") adds to splitPairs so it does NOT auto-re-merge.
    {
        PeerProtocol::PeerHostTopology hardWin = winTopo;
        hardWin.displays = {
            makeDesc("w-hard", "Mi Hard", "XMI27B3", 424242u, 19, 2025, "hdmi", 597, 336, 3840, 2160, true, false),
        };
        PeerProtocol::PeerHostTopology hardMac = macTopo;
        hardMac.displays = {
            makeDesc("m-hard", "Mi Hard", "XMI27B3", 424242u, 19, 2025, "dp", 597, 336, 3840, 2160, true, false),
        };
        PeerProtocol::PhysicalTopologyConfig emptyCfg{};
        auto resHard = PhysicalTopology::ResolvePhysicalTopology(
            hardWin, hardMac, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, emptyCfg, "windows");
        assert(resHard.monitors.size() == 1u);
        assert(resHard.monitors[0].merged);
        assert(resHard.monitors[0].isHardMatch);

        auto hardSplitOpt = PhysicalTopology::SplitGroup(
            resHard.monitors[0].stableKey, emptyCfg, resHard, "win-1", 3000);
        assert(hardSplitOpt.has_value());
        assert(PhysicalTopology::ContainsSplitPair(*hardSplitOpt, "win-1|w-hard", "mac-1|m-hard"));
        auto resAfterHardSplit = PhysicalTopology::ResolvePhysicalTopology(
            hardWin, hardMac, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, *hardSplitOpt, "windows");
        assert(resAfterHardSplit.monitors.size() == 2u);
        assert(!resAfterHardSplit.monitors[0].merged && !resAfterHardSplit.monitors[1].merged);
        assert(!resAfterHardSplit.monitors[0].isHardMatch && !resAfterHardSplit.monitors[1].isHardMatch);
        assert(resAfterHardSplit.suspectCount == 0u);

        // Materialized hard-match group ("grp:...") must ALSO detect isHardMatch == true and add splitPairs on split
        auto matHardOpt = PhysicalTopology::SetPortLabel(
            resHard.monitors[0].stableKey, resHard.monitors[0].ports[0].portId, "HDMI 1",
            emptyCfg, resHard, "win-1", 3050);
        assert(matHardOpt.has_value());
        auto resMatHard = PhysicalTopology::ResolvePhysicalTopology(
            hardWin, hardMac, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, *matHardOpt, "windows");
        assert(resMatHard.monitors.size() == 1u);
        assert(resMatHard.monitors[0].stableKey.rfind("grp:", 0) == 0);
        assert(resMatHard.monitors[0].isHardMatch);
        auto matHardSplitOpt = PhysicalTopology::SplitGroup(
            resMatHard.monitors[0].stableKey, *matHardOpt, resMatHard, "win-1", 3100);
        assert(matHardSplitOpt.has_value());
        assert(PhysicalTopology::ContainsSplitPair(*matHardSplitOpt, "win-1|w-hard", "mac-1|m-hard"));
        auto resAfterMatHardSplit = PhysicalTopology::ResolvePhysicalTopology(
            hardWin, hardMac, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, *matHardSplitOpt, "windows");
        assert(resAfterMatHardSplit.monitors.size() == 2u);
        assert(!resAfterMatHardSplit.monitors[0].merged && !resAfterMatHardSplit.monitors[1].merged);
    }

    // 5. LWW acceptance rules
    PeerProtocol::PhysicalTopologyConfig a{};
    a.revision = 2; a.updatedAtMs = 1000; a.originHostId = "host-a";
    PeerProtocol::PhysicalTopologyConfig b = a;
    b.revision = 3;
    assert(PhysicalTopology::ShouldAcceptPhysicalTopology(b, a));
    assert(!PhysicalTopology::ShouldAcceptPhysicalTopology(a, b));
    b.revision = 2; b.updatedAtMs = 1001;
    assert(PhysicalTopology::ShouldAcceptPhysicalTopology(b, a));
    b.updatedAtMs = 1000; b.originHostId = "host-b";
    assert(PhysicalTopology::ShouldAcceptPhysicalTopology(b, a));
    assert(!PhysicalTopology::ShouldAcceptPhysicalTopology(a, b));
    assert(!PhysicalTopology::ShouldAcceptPhysicalTopology(a, a));
}

void TestWorkbenchPhysicalFrames()
{
    PhysicalTopology::ResolvedPhysicalMonitor monitor{};
    monitor.endpointKeys = { "win|left", "mac|right" };
    std::unordered_map<std::string, PeerProtocol::UnifiedDisplayPlacement> placements;
    assert(!ResolveDesktopFrame(monitor, placements));

    auto& left = placements["win|left"];
    left.xMm = -337.25;
    left.yMm = 51.125;
    left.widthMm = 337.25;
    left.heightMm = 599.75;
    DesktopFrameUm const expected{ -337250, 51125, 337250, 599750 };
    assert(ResolveDesktopFrame(monitor, placements) == expected);
    placements["mac|right"] = left;
    assert(ResolveDesktopFrame(monitor, placements) == expected);
    placements.at("mac|right").xMm = 0.;
    assert(!ResolveDesktopFrame(monitor, placements)); // Ambiguous unless the active endpoint identifies it.
    PhysicalTopology::ResolvedPhysicalPort port{};
    port.active = true;
    port.endpointKey = "win|left";
    monitor.ports.push_back(port);
    assert(ResolveDesktopFrame(monitor, placements) == expected);

    placements.erase("mac|right");
    left.heightMm = std::numeric_limits<double>::quiet_NaN();
    assert(!ResolveDesktopFrame(monitor, placements));
    left.heightMm = 0.;
    assert(!ResolveDesktopFrame(monitor, placements));
    left.heightMm = 320.;
    left.xMm = kMaxArrangementCoordMm + 1.;
    assert(!ResolveDesktopFrame(monitor, placements));
}

void TestTopologyBridgeSerializationCommandsAndSizeBudget()
{
    ArrangementController ctrl;
    MockArrangementHost host;

    TopologyStateDto topo{};
    topo.suspectCount = 1u;
    topo.hosts = {
        TopoHostDto{ 0u, "Windows", true, true },
        TopoHostDto{ 1u, "Mac", false, true },
    };

    // Build 8 monitors x 4 ports each to verify JSON schema & 128 KiB budget
    uint32_t nextPortId = 101u;
    for (uint32_t i = 1u; i <= 8u; ++i)
    {
        TopoMonitorDto m{};
        m.id = i;
        m.name = "Redmi G Pro 27U #" + std::to_string(i);
        m.pnp = "XMI27B3";
        m.week = 19u;
        m.year = 2025u;
        m.mmW = (i % 2u == 0u) ? 336u : 597u;
        m.mmH = (i % 2u == 0u) ? 597u : 336u;
        m.pxW = (i % 2u == 0u) ? 2160u : 3840u;
        m.pxH = (i % 2u == 0u) ? 3840u : 2160u;
        m.portrait = (i % 2u == 0u);
        m.builtin = (i == 8u);
        m.merged = (i == 1u);
        m.needsActiveChoice = (i == 1u);
        m.suspectGroup = (i == 2u || i == 3u) ? 1u : 0u;
        m.suspectHint = (m.suspectGroup > 0u) ? "同型号 · 2025W19 · DP/HDMI" : "";
        m.hz = (i == 1u) ? 160u : 60u;
        m.displayKey = (i == 1u) ? 42u : 0u;
        m.off = (i == 4u);
        m.offline = (i == 5u);
        m.activeOnLocal = (i == 1u);
        if (i == 1u) m.desktopUm = DesktopFrameUm{ -337250, 51125, 337250, 599750 };
        for (int p = 0; p < 4; ++p)
        {
            TopoPortDto pd{};
            pd.id = nextPortId++;
            pd.label = (p == 0) ? "DP 1" : (p == 1) ? "HDMI 1" : (p == 2) ? "USB-C" : "HDMI 2";
            pd.kind = (p == 0) ? "dp" : (p == 2) ? "usbc" : "hdmi";
            pd.host = (p == 0) ? 0 : (p == 1) ? 1 : -1;
            pd.confirmed = (p < 2);
            pd.active = (p == 0);
            pd.detected = (p < 2);
            pd.canActivate = (p < 2);
            m.ports.push_back(std::move(pd));
        }
        topo.monitors.push_back(std::move(m));
    }

    auto arrDto = ctrl.SyncFromHost(TwoDisplayBase(), false, false, false, false, true, topo);
    assert(arrDto.topology.has_value());

    // Serialize through full SnapshotSerializer to check schema & < 128 KiB size budget
    ArrangementBridge arrBridge;
    SnapshotSections sections{};
    sections.layout = arrBridge.BindSection(arrDto);
    std::vector<BoundDisplay> displays;
    auto fullSnap = SnapshotSerializer::Serialize(1u, 1u, displays, false, 0u, "", sections);
    assert(fullSnap.has_value());
    assert(fullSnap->size() < kMaxGpuiSnapshotJsonBytes);
    assert(fullSnap->size() < 16384u); // Well under 128 KiB
    assert(StrictJsonValidator(*fullSnap).Validate());
    assert(fullSnap->find(R"("topology":{"monitors":[)") != std::string::npos);
    assert(fullSnap->find(R"("merged":true,"needsActiveChoice":true)") != std::string::npos);
    assert(fullSnap->find(R"("merged":false,"needsActiveChoice":false)") != std::string::npos);
    assert(fullSnap->find(R"("suspectGroup":1,"suspectHint":"同型号 · 2025W19 · DP/HDMI")") != std::string::npos);
    assert(fullSnap->find(R"("hz":160,"displayKey":42,"off":false,"offline":false,"activeOnLocal":true)") != std::string::npos);
    assert(fullSnap->find(R"("hz":60,"displayKey":0,"off":true,"offline":false,"activeOnLocal":false)") != std::string::npos);
    assert(fullSnap->find(R"("hz":60,"displayKey":0,"off":false,"offline":true,"activeOnLocal":false)") != std::string::npos);
    assert(fullSnap->find(R"("canActivate":true)") != std::string::npos);
    assert(fullSnap->find(R"("desktopUm":[-337250,51125,337250,599750])") != std::string::npos);
    assert(fullSnap->find(R"("hosts":[{"id":0,"name":"Windows","local":true,"online":true},{"id":1,"name":"Mac","local":false,"online":true}],"suspectCount":1,"undoMergeId":0})") != std::string::npos);

    // Also verify nonzero undoMergeId serialization & budget
    topo.undoMergeId = 1u;
    auto arrDtoUndo = ctrl.SyncFromHost(TwoDisplayBase(), false, false, false, false, true, topo);
    sections.layout = arrBridge.BindSection(arrDtoUndo);
    auto fullSnapUndo = SnapshotSerializer::Serialize(1u, 2u, displays, false, 0u, "", sections);
    assert(fullSnapUndo.has_value());
    assert(fullSnapUndo->size() < kMaxGpuiSnapshotJsonBytes);
    assert(fullSnapUndo->size() < 16384u);
    assert(StrictJsonValidator(*fullSnapUndo).Validate());
    assert(fullSnapUndo->find(R"("suspectCount":1,"undoMergeId":1})") != std::string::npos);

    // Test all 8 layout.topo.* commands on ArrangementController
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.merge", 1u, 0u), host) == "ok");
    assert(host.topoMergeCalls == 1 && host.lastTopoKey == 1u && host.lastTopoValue == 0u);
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.merge", 2u, 3u), host) == "ok");
    assert(host.topoMergeCalls == 2 && host.lastTopoKey == 2u && host.lastTopoValue == 3u);
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.merge", 0u, 0u), host) == "layoutDenied");

    assert(ctrl.HandleCommand(MakeCmd("layout.topo.split", 1u, 0u), host) == "ok");
    assert(host.topoSplitCalls == 1 && host.lastTopoKey == 1u);

    assert(ctrl.HandleCommand(MakeCmd("layout.topo.separate", 2u, 0u), host) == "ok");
    assert(host.topoSeparateCalls == 1 && host.lastTopoKey == 2u);
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.separate", 0u, 0u), host) == "layoutDenied");
    assert(host.topoSeparateCalls == 1);

    assert(ctrl.HandleCommand(MakeCmd("layout.topo.wire", 101u, 1u), host) == "ok");
    assert(host.topoWireCalls == 1 && host.lastTopoValue == 1u);
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.wire", 101u, 0xFFFFu), host) == "ok");
    assert(host.topoWireCalls == 2 && host.lastTopoValue == 0xFFFFu);
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.wire", 101u, 2u), host) == "layoutDenied");

    assert(ctrl.HandleCommand(MakeCmd("layout.topo.activate", 101u, 1u), host) == "ok");
    assert(host.topoActivateCalls == 1);
    host.nextActivateProtected = true;
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.activate", 101u, 1u), host) == "protected");
    host.nextActivateProtected = false;
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.activate", 101u, 0u), host) == "layoutDenied");

    // portLabel preset (1..7) and custom (0 + text)
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.portLabel", 101u, 4u), host) == "ok");
    assert(host.topoLabelCalls == 1 && host.lastTopoValue == 4u);
    auto customLabelCmd = MakeCmd("layout.topo.portLabel", 101u, 0u);
    customLabelCmd.text = "雷电 4";
    assert(ctrl.HandleCommand(customLabelCmd, host) == "ok");
    assert(host.topoLabelCalls == 2 && host.lastTopoText == "雷电 4");
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.portLabel", 101u, 0u), host) == "layoutDenied"); // empty text
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.portLabel", 101u, 8u), host) == "layoutDenied");

    assert(ctrl.HandleCommand(MakeCmd("layout.topo.portAdd", 1u, 2u), host) == "ok");
    assert(host.topoAddCalls == 1 && host.lastTopoValue == 2u);
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.portAdd", 1u, 0u), host) == "layoutDenied");
    assert(ctrl.HandleCommand(MakeCmd("layout.topo.portAdd", 1u, 4u), host) == "layoutDenied");

    assert(ctrl.HandleCommand(MakeCmd("layout.topo.portRemove", 103u, 0u), host) == "ok");
    assert(host.topoRemoveCalls == 1 && host.lastTopoKey == 103u);

    // End-to-end forwarding through DisplayBridge::HandleCommandJson with key != 0 & text
    struct TopoRoutingBackend final : IHostBackend
    {
        ArrangementController& ctrl;
        MockArrangementHost& arrHost;
        TopoRoutingBackend(ArrangementController& c, MockArrangementHost& h) : ctrl(c), arrHost(h) {}
        bool SelectDisplay(int) override { return true; }
        bool SetBrightness(int, int) override { return true; }
        bool SetBuiltinBrightness(int) override { return true; }
        bool SwitchInput(int, bool, uint32_t) override { return true; }
        bool SetDisplayPower(int, bool) override { return true; }
        bool RefreshDisplays() override { return true; }
        bool WakeAllDisplays() override { return true; }
        std::string DispatchArrangementCommandResult(const CommandJson& cmd) override
        {
            return ctrl.HandleCommand(cmd, arrHost);
        }
    };
    DisplayBridge dispBridge;
    SnapshotBuildInput dispIn{};
    dispIn.session = 55u;
    dispBridge.UpdateState(dispIn);
    TopoRoutingBackend routingBackend{ ctrl, host };

    CommandJson wireCmd{};
    wireCmd.version = kProtocolVersion;
    wireCmd.session = 55u;
    wireCmd.generation = dispBridge.Generation();
    wireCmd.key = 101u;
    wireCmd.request = 1u;
    wireCmd.op = "layout.topo.portLabel";
    wireCmd.value = 0u;
    wireCmd.text = "USB-C Main";
    auto wireJson = BuildCommandJson(wireCmd);
    assert(wireJson.has_value());
    auto wireRes = dispBridge.HandleCommandJson(*wireJson, routingBackend, 55u);
    assert(wireRes.status == "ok");
    assert(host.lastTopoText == "USB-C Main");

    host.nextActivateProtected = true;
    wireCmd.request = 2u;
    wireCmd.op = "layout.topo.activate";
    wireCmd.value = 1u;
    wireCmd.text.clear();
    auto actJson = BuildCommandJson(wireCmd);
    assert(actJson.has_value());
    auto actRes = dispBridge.HandleCommandJson(*actJson, routingBackend, 55u);
    assert(actRes.status == "protected");
    host.nextActivateProtected = false;

    wireCmd.request = 3u;
    wireCmd.op = "layout.topo.separate";
    wireCmd.key = 3u;
    wireCmd.value = 0u;
    auto sepJson = BuildCommandJson(wireCmd);
    assert(sepJson.has_value());
    auto sepRes = dispBridge.HandleCommandJson(*sepJson, routingBackend, 55u);
    assert(sepRes.status == "ok");
    assert(host.topoSeparateCalls == 2 && host.lastTopoKey == 3u);
}

void TestPhysicalTopologyDualActiveNeedsChoiceAndManualToggleSync()
{
    auto makeDesc = [](
        std::string key,
        std::string name,
        std::string pnp,
        uint32_t serial,
        int week,
        int year,
        std::string transport,
        double wMm,
        double hMm,
        int pxW,
        int pxH,
        bool active = true,
        bool builtin = false)
    {
        PeerProtocol::PeerDisplayDescriptor d{};
        d.displayKey = std::move(key);
        d.name = std::move(name);
        d.pnpId = std::move(pnp);
        d.serialNumber = serial;
        d.manufactureWeek = week;
        d.manufactureYear = year;
        d.transportFamily = std::move(transport);
        d.orientedWidthMm = wMm;
        d.orientedHeightMm = hMm;
        d.boundsW = static_cast<double>(pxW);
        d.boundsH = static_cast<double>(pxH);
        d.pixelWidth = pxW;
        d.pixelHeight = pxH;
        d.isActive = active;
        d.isBuiltin = builtin;
        return d;
    };

    // 1. Dual-active merge (liveActiveCount == 2) -> activePortId == nullopt, needsActiveChoice == true,
    //    BOTH ports resolve active == false and canActivate == true.
    PeerProtocol::PeerHostTopology winTopo{};
    winTopo.hostId = "win-1";
    winTopo.hostName = "Windows PC";
    winTopo.os = "windows";
    winTopo.displays = {
        makeDesc("WinDisp-A", "Mi 27U", "XMI27B3", 0, 19, 2025, "hdmi", 597, 336, 3840, 2160, true, false),
    };

    PeerProtocol::PeerHostTopology macTopo{};
    macTopo.hostId = "mac-1";
    macTopo.hostName = "MacBook";
    macTopo.os = "macos";
    macTopo.displays = {
        makeDesc("MacDisp-A", "Mi 27U", "XMI27B3", 0, 19, 2025, "dp", 597, 336, 3840, 2160, true, false),
    };

    PeerProtocol::PhysicalTopologyConfig emptyCfg{};
    auto resInitial = PhysicalTopology::ResolvePhysicalTopology(
        winTopo, macTopo, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, emptyCfg, "windows");
    assert(resInitial.monitors.size() == 2u);
    assert(!resInitial.monitors[0].needsActiveChoice);
    assert(!resInitial.monitors[1].needsActiveChoice);
    assert(resInitial.suspectCount == 1u);

    auto dualMergedOpt = PhysicalTopology::MergeSuspectGroup(1u, emptyCfg, resInitial, "win-1", 1000);
    assert(dualMergedOpt.has_value());
    assert(dualMergedOpt->mergedGroups.size() == 1u);
    assert(!dualMergedOpt->mergedGroups[0].activePortId.has_value());

    auto resDualMerged = PhysicalTopology::ResolvePhysicalTopology(
        winTopo, macTopo, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, *dualMergedOpt, "windows");
    assert(resDualMerged.monitors.size() == 1u);
    auto const& dualMon = resDualMerged.monitors[0];
    assert(dualMon.merged);
    assert(dualMon.needsActiveChoice);
    assert(dualMon.ports.size() == 2u);
    std::string winPortId, macPortId;
    for (auto const& p : dualMon.ports)
    {
        assert(!p.active);
        assert(p.canActivate);
        if (p.host == 0) winPortId = p.portId;
        if (p.host == 1) macPortId = p.portId;
    }
    assert(!winPortId.empty() && !macPortId.empty());

    // 2. Single-active merge (liveActiveCount == 1) -> activePortId set to uniquely active port, needsActiveChoice == false.
    PeerProtocol::PeerHostTopology winInactiveTopo = winTopo;
    winInactiveTopo.displays[0].isActive = false;
    auto resSingleInit = PhysicalTopology::ResolvePhysicalTopology(
        winInactiveTopo, macTopo, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, emptyCfg, "windows");
    auto singleMergedOpt = PhysicalTopology::MergeSuspectGroup(1u, emptyCfg, resSingleInit, "win-1", 1100);
    assert(singleMergedOpt.has_value());
    assert(singleMergedOpt->mergedGroups.size() == 1u);
    assert(singleMergedOpt->mergedGroups[0].activePortId.has_value());
    assert(*singleMergedOpt->mergedGroups[0].activePortId == "det:mac-1|MacDisp-A");

    auto resSingleMerged = PhysicalTopology::ResolvePhysicalTopology(
        winInactiveTopo, macTopo, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, *singleMergedOpt, "windows");
    assert(resSingleMerged.monitors.size() == 1u);
    assert(resSingleMerged.monitors[0].merged);
    assert(!resSingleMerged.monitors[0].needsActiveChoice);
    for (auto const& p : resSingleMerged.monitors[0].ports)
    {
        if (p.host == 1) assert(p.active);
        if (p.host == 0) assert(!p.active);
    }

    // 3. MutateMonitorPorts materializing a hard-matched dual-active group keeps activePortId == nullopt.
    PeerProtocol::PeerHostTopology hardWinTopo = winTopo;
    hardWinTopo.displays[0].serialNumber = 987654u;
    PeerProtocol::PeerHostTopology hardMacTopo = macTopo;
    hardMacTopo.displays[0].serialNumber = 987654u;
    auto resHard = PhysicalTopology::ResolvePhysicalTopology(
        hardWinTopo, hardMacTopo, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, emptyCfg, "windows");
    assert(resHard.monitors.size() == 1u);
    assert(resHard.monitors[0].merged);
    assert(resHard.monitors[0].needsActiveChoice);
    for (auto const& p : resHard.monitors[0].ports)
    {
        assert(!p.active && p.canActivate);
    }
    auto materializedHardOpt = PhysicalTopology::SetPortLabel(
        resHard.monitors[0].stableKey,
        resHard.monitors[0].ports[0].portId,
        "HDMI 1",
        emptyCfg,
        resHard,
        "win-1",
        1200);
    assert(materializedHardOpt.has_value());
    assert(materializedHardOpt->mergedGroups.size() == 1u);
    assert(!materializedHardOpt->mergedGroups[0].activePortId.has_value());

    // 4. ActivatePort on a needsActiveChoice monitor transitions nullopt -> macPortId,
    //    ChangedActivePortGroups includes it, ComputeActivePortOsActions disconnects local port,
    //    and re-resolve yields needsActiveChoice == false with chosen port active == true.
    auto actOpt = PhysicalTopology::ActivatePort(
        dualMon.stableKey, macPortId, *dualMergedOpt, resDualMerged, "win-1", 1300);
    assert(actOpt.has_value());
    assert(actOpt->config.mergedGroups[0].activePortId.has_value());
    assert(*actOpt->config.mergedGroups[0].activePortId == macPortId);

    auto changedGroups = PhysicalTopology::ChangedActivePortGroups(*dualMergedOpt, actOpt->config);
    assert(changedGroups.size() == 1u);
    assert(changedGroups[0].activePortId.has_value() && *changedGroups[0].activePortId == macPortId);

    auto osActions = PhysicalTopology::ComputeActivePortOsActions(
        *dualMergedOpt, actOpt->config, "win-1", winTopo);
    assert(osActions.reconnectDisplayKeys.empty());
    assert(osActions.disconnectDisplayKeys.size() == 1u);
    assert(osActions.disconnectDisplayKeys[0] == "WinDisp-A");

    auto resAfterAct = PhysicalTopology::ResolvePhysicalTopology(
        winTopo, macTopo, "win-1", "Windows PC", "mac-1", "MacBook", "macos", true, actOpt->config, "windows");
    assert(resAfterAct.monitors.size() == 1u);
    assert(!resAfterAct.monitors[0].needsActiveChoice);
    for (auto const& p : resAfterAct.monitors[0].ports)
    {
        if (p.portId == macPortId) assert(p.active);
        if (p.portId == winPortId) assert(!p.active);
    }

    // Also verify missing group in prevConfig (hard-matched -> ActivatePort materializes group) triggers ChangedActivePortGroups
    std::string hardMacPortId;
    for (auto const& p : resHard.monitors[0].ports)
    {
        if (p.host == 1) hardMacPortId = p.portId;
    }
    auto hardActOpt = PhysicalTopology::ActivatePort(
        resHard.monitors[0].stableKey, hardMacPortId, emptyCfg, resHard, "win-1", 1350);
    assert(hardActOpt.has_value());
    auto hardChanged = PhysicalTopology::ChangedActivePortGroups(emptyCfg, hardActOpt->config);
    assert(hardChanged.size() == 1u);
    auto hardActions = PhysicalTopology::ComputeActivePortOsActions(
        emptyCfg, hardActOpt->config, "win-1", hardWinTopo);
    assert(hardActions.disconnectDisplayKeys.size() == 1u);
    assert(hardActions.disconnectDisplayKeys[0] == "WinDisp-A");

    // 5. DeduplicateSharedPeerDisplays keeps BOTH local & peer placements when mergedGroup.activePortId == nullopt
    //    (even when PNP+serial would otherwise match SamePhysicalMonitor!), and drops inactive side once set.
    {
        PeerProtocol::UnifiedDisplayPlacement localPl{};
        localPl.hostId = "win-1";
        localPl.displayKey = "WinDisp-A";
        localPl.pnpId = "XMI27B3";
        localPl.serialNumber = 987654u;

        PeerProtocol::UnifiedDisplayPlacement peerPl{};
        peerPl.hostId = "mac-1";
        peerPl.displayKey = "MacDisp-A";
        peerPl.pnpId = "XMI27B3";
        peerPl.serialNumber = 987654u;

        std::vector<PeerProtocol::UnifiedDisplayPlacement> locals = { localPl };
        std::vector<PeerProtocol::UnifiedDisplayPlacement> peers = { peerPl };
        PeerLayout::DeduplicateSharedPeerDisplays(locals, peers, &(*dualMergedOpt));
        assert(locals.size() == 1u);
        assert(peers.size() == 1u);

        // Once activePortId == macPortId -> drops local, keeps peer
        PeerLayout::DeduplicateSharedPeerDisplays(locals, peers, &actOpt->config);
        assert(locals.empty());
        assert(peers.size() == 1u);

        // Once activePortId == winPortId -> drops peer, keeps local
        auto actWinOpt = PhysicalTopology::ActivatePort(
            dualMon.stableKey, winPortId, *dualMergedOpt, resDualMerged, "win-1", 1380);
        assert(actWinOpt.has_value());
        locals = { localPl };
        peers = { peerPl };
        PeerLayout::DeduplicateSharedPeerDisplays(locals, peers, &actWinOpt->config);
        assert(locals.size() == 1u);
        assert(peers.empty());
    }

    // 6. SyncManualDisplayToggle: enable & disable transitions + no-op cases + case-insensitive key matching.
    {
        // 6a. Enable from nullopt -> sets local port
        auto syncEnFromNull = PhysicalTopology::SyncManualDisplayToggle(
            "win-1", "windisp-a", /*enabled=*/true, *dualMergedOpt, winTopo, macTopo, 2000);
        assert(syncEnFromNull.has_value());
        assert(syncEnFromNull->changedGroups.size() == 1u);
        assert(syncEnFromNull->config.revision == dualMergedOpt->revision + 1u);
        assert(syncEnFromNull->config.originHostId == "win-1");
        assert(syncEnFromNull->config.mergedGroups[0].activePortId.has_value());
        assert(*syncEnFromNull->config.mergedGroups[0].activePortId == winPortId);

        // 6b. Enable when already local -> no-op (nullopt)
        auto syncEnNoop = PhysicalTopology::SyncManualDisplayToggle(
            "win-1", "WinDisp-A", /*enabled=*/true, syncEnFromNull->config, winTopo, macTopo, 2100);
        assert(!syncEnNoop.has_value());

        // 6c. Enable from peer -> switches to local
        auto syncEnFromPeer = PhysicalTopology::SyncManualDisplayToggle(
            "win-1", "WinDisp-A", /*enabled=*/true, actOpt->config, winTopo, macTopo, 2200);
        assert(syncEnFromPeer.has_value());
        assert(*syncEnFromPeer->config.mergedGroups[0].activePortId == winPortId);

        // 6d. Disable when activePortId == local and single active peer exists -> switches to peer
        auto syncDisToPeer = PhysicalTopology::SyncManualDisplayToggle(
            "win-1", "WinDisp-A", /*enabled=*/false, syncEnFromPeer->config, winInactiveTopo, macTopo, 2300);
        assert(syncDisToPeer.has_value());
        assert(syncDisToPeer->changedGroups.size() == 1u);
        assert(syncDisToPeer->config.mergedGroups[0].activePortId.has_value());
        assert(*syncDisToPeer->config.mergedGroups[0].activePortId == macPortId);

        // 6e. Disable when activePortId == nullopt and single active peer exists -> switches to peer
        auto syncDisFromNullToPeer = PhysicalTopology::SyncManualDisplayToggle(
            "win-1", "WinDisp-A", /*enabled=*/false, *dualMergedOpt, winInactiveTopo, macTopo, 2400);
        assert(syncDisFromNullToPeer.has_value());
        assert(syncDisFromNullToPeer->config.mergedGroups[0].activePortId.has_value());
        assert(*syncDisFromNullToPeer->config.mergedGroups[0].activePortId == macPortId);

        // 6f. Disable when activePortId == local and NO active alternative (peer inactive) -> clears to nullopt
        PeerProtocol::PeerHostTopology macInactiveTopo = macTopo;
        macInactiveTopo.displays[0].isActive = false;
        auto syncDisToNull = PhysicalTopology::SyncManualDisplayToggle(
            "win-1", "WinDisp-A", /*enabled=*/false, syncEnFromPeer->config, winInactiveTopo, macInactiveTopo, 2500);
        assert(syncDisToNull.has_value());
        assert(!syncDisToNull->config.mergedGroups[0].activePortId.has_value());

        // 6g. Disable when activePortId == nullopt and NO active alternative -> no-op
        auto syncDisNullNoop = PhysicalTopology::SyncManualDisplayToggle(
            "win-1", "WinDisp-A", /*enabled=*/false, *dualMergedOpt, winInactiveTopo, macInactiveTopo, 2600);
        assert(!syncDisNullNoop.has_value());
    }
}

void TestPhysicalTopologyPanelControlFieldsAllStates()
{
    auto makeDesc = [](
        std::string key,
        std::string name,
        std::string pnp,
        uint32_t serial,
        std::string transport,
        int hz,
        bool active,
        bool builtin = false)
    {
        PeerProtocol::PeerDisplayDescriptor d{};
        d.displayKey = std::move(key);
        d.name = std::move(name);
        d.pnpId = std::move(pnp);
        d.serialNumber = serial;
        d.manufactureWeek = 10;
        d.manufactureYear = 2025;
        d.transportFamily = std::move(transport);
        d.orientedWidthMm = 597.0;
        d.orientedHeightMm = 336.0;
        d.boundsW = 3840.0;
        d.boundsH = 2160.0;
        d.pixelWidth = 3840;
        d.pixelHeight = 2160;
        d.isActive = active;
        d.isBuiltin = builtin;
        d.refreshRateHz = hz;
        return d;
    };

    auto findMonByKey = [](PhysicalTopology::ResolvedPhysicalTopology const& topo, std::string_view keyPart)
        -> PhysicalTopology::ResolvedPhysicalMonitor const*
    {
        for (auto const& m : topo.monitors)
        {
            if (m.stableKey.find(keyPart) != std::string::npos) return &m;
        }
        return nullptr;
    };

    // Case 1 & 2: Standalone local active vs standalone local soft-disconnected
    {
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-1";
        winTopo.hostName = "Windows";
        winTopo.os = "windows";
        winTopo.displays = {
            makeDesc("w-active", "Win Active", "DEL0001", 101u, "dp", 144, true, false),
            makeDesc("w-softoff", "Win SoftOff", "DEL0002", 102u, "hdmi", 120, false, false),
            makeDesc("w-builtin", "Laptop", "BOE0001", 0u, "dp", 165, true, true),
        };
        PeerProtocol::PhysicalTopologyConfig cfg{};
        auto res = PhysicalTopology::ResolvePhysicalTopology(
            winTopo, std::nullopt, "win-1", "Windows", std::nullopt, std::nullopt, "macos", false, cfg, "windows");

        auto const* mAct = findMonByKey(res, "w-active");
        assert(mAct != nullptr);
        assert(mAct->hz == 144u);
        assert(mAct->localDisplayKey == "w-active");
        assert(!mAct->off);
        assert(!mAct->offline);
        assert(mAct->activeOnLocal);

        auto const* mOff = findMonByKey(res, "w-softoff");
        assert(mOff != nullptr);
        assert(mOff->hz == 120u);
        assert(mOff->localDisplayKey == "w-softoff");
        assert(mOff->off);
        assert(!mOff->offline);
        assert(!mOff->activeOnLocal);

        auto const* mBuilt = findMonByKey(res, "w-builtin");
        assert(mBuilt != nullptr);
        assert(mBuilt->builtin);
        assert(mBuilt->hz == 165u);
        assert(mBuilt->localDisplayKey == "w-builtin");
        assert(!mBuilt->off && !mBuilt->offline && mBuilt->activeOnLocal);
    }

    // Case 3: Merged shared monitor displaying on peer (peer.isActive == true, local.isActive == false)
    // CRITICAL invariant: off MUST be false, activeOnLocal MUST be false, localDisplayKey preserved, hz from active rep
    {
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-1";
        winTopo.hostName = "Windows";
        winTopo.os = "windows";
        winTopo.displays = {
            makeDesc("w-shared", "Redmi 27U", "XMI27B3", 777u, "hdmi", 144, false, false),
        };
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-1";
        macTopo.hostName = "MacBook";
        macTopo.os = "macos";
        macTopo.displays = {
            makeDesc("m-shared", "Redmi 27U", "XMI27B3", 777u, "dp", 160, true, false),
        };
        PeerProtocol::PhysicalTopologyConfig cfg{};
        auto res = PhysicalTopology::ResolvePhysicalTopology(
            winTopo, macTopo, "win-1", "Windows", "mac-1", "MacBook", "macos", true, cfg, "windows");
        assert(res.monitors.size() == 1u);
        auto const& m = res.monitors[0];
        assert(m.merged);
        assert(m.hz == 160u); // rep is active peer endpoint (160 Hz)
        assert(m.localDisplayKey == "w-shared");
        assert(!m.off); // CRITICAL: active on peer -> NOT off!
        assert(!m.offline);
        assert(!m.activeOnLocal);
    }

    // Case 4: Merged shared monitor active on local, rep.hz == 0 -> falls back to peer endpoint's hz
    {
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-1";
        winTopo.hostName = "Windows";
        winTopo.os = "windows";
        winTopo.displays = {
            makeDesc("w-loc", "Studio", "XMI27B3", 888u, "hdmi", 0, true, false),
        };
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-1";
        macTopo.hostName = "MacBook";
        macTopo.os = "macos";
        macTopo.displays = {
            makeDesc("m-rem", "Studio", "XMI27B3", 888u, "dp", 120, false, false),
        };
        PeerProtocol::PhysicalTopologyConfig cfg{};
        auto res = PhysicalTopology::ResolvePhysicalTopology(
            winTopo, macTopo, "win-1", "Windows", "mac-1", "MacBook", "macos", true, cfg, "windows");
        assert(res.monitors.size() == 1u);
        auto const& m = res.monitors[0];
        assert(m.merged);
        assert(m.hz == 120u); // fallback from non-rep endpoint
        assert(m.localDisplayKey == "w-loc");
        assert(!m.off);
        assert(!m.offline);
        assert(m.activeOnLocal);
    }

    // Case 5: Merged shared monitor with BOTH endpoints inactive -> off == true, activeOnLocal == false
    {
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-1";
        winTopo.hostName = "Windows";
        winTopo.os = "windows";
        winTopo.displays = {
            makeDesc("w-bothoff", "Redmi", "XMI27B3", 999u, "hdmi", 160, false, false),
        };
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-1";
        macTopo.hostName = "MacBook";
        macTopo.os = "macos";
        macTopo.displays = {
            makeDesc("m-bothoff", "Redmi", "XMI27B3", 999u, "dp", 0, false, false),
        };
        PeerProtocol::PhysicalTopologyConfig cfg{};
        auto res = PhysicalTopology::ResolvePhysicalTopology(
            winTopo, macTopo, "win-1", "Windows", "mac-1", "MacBook", "macos", true, cfg, "windows");
        assert(res.monitors.size() == 1u);
        auto const& m = res.monitors[0];
        assert(m.merged);
        assert(m.hz == 160u);
        assert(m.localDisplayKey == "w-bothoff");
        assert(m.off);
        assert(!m.offline);
        assert(!m.activeOnLocal);
    }

    // Case 6: Merged shared monitor with dual active (needsActiveChoice == true) -> activeOnLocal == true,
    //         and once peer port is activated -> needsActiveChoice == false && activeOnLocal == false.
    {
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-1";
        winTopo.hostName = "Windows";
        winTopo.os = "windows";
        winTopo.displays = {
            makeDesc("w-dual", "Dual", "XMI27B3", 555u, "hdmi", 144, true, false),
        };
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-1";
        macTopo.hostName = "MacBook";
        macTopo.os = "macos";
        macTopo.displays = {
            makeDesc("m-dual", "Dual", "XMI27B3", 555u, "dp", 120, true, false),
        };
        PeerProtocol::PhysicalTopologyConfig cfg{};
        auto resDual = PhysicalTopology::ResolvePhysicalTopology(
            winTopo, macTopo, "win-1", "Windows", "mac-1", "MacBook", "macos", true, cfg, "windows");
        assert(resDual.monitors.size() == 1u);
        auto const& mDual = resDual.monitors[0];
        assert(mDual.merged && mDual.needsActiveChoice);
        assert(mDual.hz == 144u); // active local rep preferred
        assert(mDual.localDisplayKey == "w-dual");
        assert(!mDual.off && !mDual.offline);
        assert(mDual.activeOnLocal); // needsActiveChoice + localEndpoint->isActive

        // Activate peer port -> activeOnLocal becomes false
        std::string macPortId;
        for (auto const& p : mDual.ports)
        {
            if (p.host == 1) macPortId = p.portId;
        }
        assert(!macPortId.empty());
        auto actOpt = PhysicalTopology::ActivatePort(mDual.stableKey, macPortId, cfg, resDual, "win-1", 5000);
        assert(actOpt.has_value());
        auto resAfter = PhysicalTopology::ResolvePhysicalTopology(
            winTopo, macTopo, "win-1", "Windows", "mac-1", "MacBook", "macos", true, actOpt->config, "windows");
        assert(resAfter.monitors.size() == 1u);
        assert(!resAfter.monitors[0].needsActiveChoice);
        assert(!resAfter.monitors[0].activeOnLocal);
        assert(!resAfter.monitors[0].off);
    }

    // Case 7: Remote-only monitor (peerOnline == true vs peerOnline == false; active vs inactive)
    {
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-1";
        macTopo.hostName = "MacBook";
        macTopo.os = "macos";
        macTopo.displays = {
            makeDesc("m-only-act", "Mac Studio", "APP0001", 301u, "dp", 60, true, false),
            makeDesc("m-only-off", "Mac Off", "APP0002", 302u, "dp", 120, false, false),
        };
        PeerProtocol::PhysicalTopologyConfig cfg{};

        auto resOnline = PhysicalTopology::ResolvePhysicalTopology(
            std::nullopt, macTopo, "win-1", "Windows", "mac-1", "MacBook", "macos", true, cfg, "windows");
        auto const* mOnlineAct = findMonByKey(resOnline, "m-only-act");
        assert(mOnlineAct != nullptr);
        assert(mOnlineAct->hz == 60u);
        assert(mOnlineAct->localDisplayKey.empty());
        assert(!mOnlineAct->off && !mOnlineAct->offline && !mOnlineAct->activeOnLocal);

        auto const* mOnlineOff = findMonByKey(resOnline, "m-only-off");
        assert(mOnlineOff != nullptr);
        assert(mOnlineOff->hz == 120u);
        assert(mOnlineOff->localDisplayKey.empty());
        assert(!mOnlineOff->off); // remote-only inactive is NOT localSoftDisconnected
        assert(!mOnlineOff->offline && !mOnlineOff->activeOnLocal);

        auto resOffline = PhysicalTopology::ResolvePhysicalTopology(
            std::nullopt, macTopo, "win-1", "Windows", "mac-1", "MacBook", "macos", false, cfg, "windows");
        auto const* mOffline = findMonByKey(resOffline, "m-only-act");
        assert(mOffline != nullptr);
        assert(mOffline->localDisplayKey.empty());
        assert(!mOffline->off);
        assert(mOffline->offline);
        assert(!mOffline->activeOnLocal);
    }
}

void TestCanonicalPhysicalTopologyNamingAndOrdinalNumbering()
{
    // 1. StripOsDuplicateOrdinalSuffix 边界用例
    assert(PhysicalTopology::StripOsDuplicateOrdinalSuffix("Mi Monitor (2)") == "Mi Monitor");
    assert(PhysicalTopology::StripOsDuplicateOrdinalSuffix("Mi Monitor (1)") == "Mi Monitor");
    assert(PhysicalTopology::StripOsDuplicateOrdinalSuffix("Mi Monitor (99)") == "Mi Monitor");
    assert(PhysicalTopology::StripOsDuplicateOrdinalSuffix("  Mi Monitor (2)  ") == "Mi Monitor");
    assert(PhysicalTopology::StripOsDuplicateOrdinalSuffix("Mi Monitor (0)") == "Mi Monitor (0)");
    assert(PhysicalTopology::StripOsDuplicateOrdinalSuffix("Mi Monitor (01)") == "Mi Monitor (01)");
    assert(PhysicalTopology::StripOsDuplicateOrdinalSuffix("Mi Monitor (100)") == "Mi Monitor (100)");
    assert(PhysicalTopology::StripOsDuplicateOrdinalSuffix("Redmi (2025)") == "Redmi (2025)");
    assert(PhysicalTopology::StripOsDuplicateOrdinalSuffix("Monitor (HDMI)") == "Monitor (HDMI)");
    assert(PhysicalTopology::StripOsDuplicateOrdinalSuffix(" (2)") == "(2)");
    assert(PhysicalTopology::StripOsDuplicateOrdinalSuffix("Mi Monitor(2)") == "Mi Monitor(2)");
    assert(PhysicalTopology::StripOsDuplicateOrdinalSuffix("\xE7\xAB\x96\xE5\xB1\x8F (2)") == "\xE7\xAB\x96\xE5\xB1\x8F"); // "竖屏 (2)" -> "竖屏"

    auto makeDesc = [](std::string key, std::string name, std::string transport, bool active, bool builtin = false) {
        PeerProtocol::PeerDisplayDescriptor d{};
        d.displayKey = std::move(key);
        d.name = std::move(name);
        d.pnpId = "XMI27B3";
        d.manufactureYear = 2024;
        d.manufactureWeek = 12;
        d.transportFamily = std::move(transport);
        d.pixelWidth = 3840;
        d.pixelHeight = 2160;
        d.orientedWidthMm = 597.0;
        d.orientedHeightMm = 336.0;
        d.refreshRateHz = 60;
        d.isActive = active;
        d.isBuiltin = builtin;
        return d;
    };

    // 2. 双端真实拓扑（grp:grp-193027ed + grp:grp-38886189）：
    //    无论 Mac 报 "(2)"/"(1)" 还是 "Mi Monitor"、无论哪端活跃、无论从 Win 还是 Mac 视角解算，
    //    双端均稳定产出 "Mi Monitor (1)" 与 "Mi Monitor (2)"。
    struct Variant
    {
        std::string macName1;
        std::string macName2;
        bool g1MacActive;
        bool g2WinActive;
    };
    std::vector<Variant> const variants = {
        { "Mi Monitor (2)", "Mi Monitor (1)", true, true },
        { "Mi Monitor (2)", "Mi Monitor (1)", false, false },
        { "Mi Monitor (1)", "Mi Monitor (2)", true, false },
        { "Mi Monitor", "Mi Monitor", false, true },
    };
    for (auto const& v : variants)
    {
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-mpc";
        winTopo.hostName = "mpc";
        winTopo.os = "windows";
        winTopo.displays = {
            makeDesc("WIN-1", "Mi Monitor", "dp", !v.g1MacActive),
            makeDesc("WIN-2", "Mi Monitor", "hdmi", v.g2WinActive),
        };

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-mbp";
        macTopo.hostName = "Mac";
        macTopo.os = "macos";
        macTopo.displays = {
            makeDesc("MAC-1", v.macName1, "dp", v.g1MacActive),
            makeDesc("MAC-2", v.macName2, "hdmi", !v.g2WinActive),
        };

        PeerProtocol::PhysicalTopologyConfig cfg{};
        cfg.revision = 1u;
        PeerProtocol::PhysicalMergedGroup g1{};
        g1.groupId = "grp-193027ed";
        g1.endpointKeys = { "win-mpc|WIN-1", "mac-mbp|MAC-1" };
        PeerProtocol::PhysicalMergedGroup g2{};
        g2.groupId = "grp-38886189";
        g2.endpointKeys = { "win-mpc|WIN-2", "mac-mbp|MAC-2" };
        cfg.mergedGroups = { g1, g2 };

        auto const resWinView = PhysicalTopology::ResolvePhysicalTopology(
            winTopo, macTopo, "win-mpc", "mpc", "mac-mbp", "Mac", "macos", true, cfg, "windows");
        auto const resMacView = PhysicalTopology::ResolvePhysicalTopology(
            macTopo, winTopo, "mac-mbp", "Mac", "win-mpc", "mpc", "windows", true, cfg, "macos");

        assert(resWinView.monitors.size() == 2u);
        assert(resMacView.monitors.size() == 2u);
        assert(resWinView.monitors[0].stableKey == "grp:grp-193027ed");
        assert(resWinView.monitors[0].name == "Mi Monitor (1)");
        assert(resWinView.monitors[1].stableKey == "grp:grp-38886189");
        assert(resWinView.monitors[1].name == "Mi Monitor (2)");
        // Mac 视角与 Windows 视角 100% 一致
        assert(resMacView.monitors[0].stableKey == resWinView.monitors[0].stableKey);
        assert(resMacView.monitors[0].name == resWinView.monitors[0].name);
        assert(resMacView.monitors[1].stableKey == resWinView.monitors[1].stableKey);
        assert(resMacView.monitors[1].name == resWinView.monitors[1].name);
    }

    // 3. 单台合并屏 "Mi Monitor (2)" -> 剥离孤立后缀为 "Mi Monitor"；独立未合并自定义屏 "侧屏" 保留不变；独立孤立后缀 "Studio (2)" 剥离为 "Studio"
    {
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-1";
        winTopo.hostName = "mpc";
        winTopo.os = "windows";
        winTopo.displays = {
            makeDesc("W-M1", "Mi Monitor (1)", "hdmi", false),
            makeDesc("W-CUSTOM", "\xE4\xBE\xA7\xE5\xB1\x8F", "dp", true), // "侧屏"
        };
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-1";
        macTopo.hostName = "Mac";
        macTopo.os = "macos";
        macTopo.displays = {
            makeDesc("M-M1", "Mi Monitor (2)", "dp", true),
            makeDesc("M-ORPHAN", "Studio (2)", "dp", true),
        };

        PeerProtocol::PhysicalTopologyConfig cfg{};
        cfg.revision = 1u;
        PeerProtocol::PhysicalMergedGroup g{};
        g.groupId = "grp-single";
        g.endpointKeys = { "win-1|W-M1", "mac-1|M-M1" };
        cfg.mergedGroups = { g };

        auto const res = PhysicalTopology::ResolvePhysicalTopology(
            winTopo, macTopo, "win-1", "mpc", "mac-1", "Mac", "macos", true, cfg, "windows");
        assert(res.monitors.size() == 3u);
        bool sawMerged = false;
        bool sawCustom = false;
        bool sawOrphan = false;
        for (auto const& m : res.monitors)
        {
            if (m.stableKey == "grp:grp-single")
            {
                assert(m.name == "Mi Monitor");
                sawMerged = true;
            }
            else if (m.stableKey == "ep:win-1|W-CUSTOM")
            {
                assert(m.name == "\xE4\xBE\xA7\xE5\xB1\x8F");
                sawCustom = true;
            }
            else if (m.stableKey == "ep:mac-1|M-ORPHAN")
            {
                assert(m.name == "Studio");
                sawOrphan = true;
            }
        }
        assert(sawMerged && sawCustom && sawOrphan);
    }

    // 4. 分支 B（各端点 baseLower 不相同，例如一端自定义别名 "横屏"、另一端 "Mi Monitor"）：优先采用活跃端口端点名
    {
        PeerProtocol::PeerHostTopology winTopo{};
        winTopo.hostId = "win-1";
        winTopo.hostName = "mpc";
        winTopo.os = "windows";
        winTopo.displays = {
            makeDesc("W-1", "\xE6\xA8\xAA\xE5\xB1\x8F", "hdmi", true), // "横屏"
        };
        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = "mac-1";
        macTopo.hostName = "Mac";
        macTopo.os = "macos";
        macTopo.displays = {
            makeDesc("M-1", "Mi Monitor (2)", "dp", false),
        };
        PeerProtocol::PhysicalTopologyConfig cfg{};
        cfg.revision = 1u;
        PeerProtocol::PhysicalMergedGroup g{};
        g.groupId = "grp-alias";
        g.endpointKeys = { "win-1|W-1", "mac-1|M-1" };
        cfg.mergedGroups = { g };

        auto const resWin = PhysicalTopology::ResolvePhysicalTopology(
            winTopo, macTopo, "win-1", "mpc", "mac-1", "Mac", "macos", true, cfg, "windows");
        auto const resMac = PhysicalTopology::ResolvePhysicalTopology(
            macTopo, winTopo, "mac-1", "Mac", "win-1", "mpc", "windows", true, cfg, "macos");
        assert(resWin.monitors.size() == 1u);
        assert(resMac.monitors.size() == 1u);
        assert(resWin.monitors[0].name == "\xE6\xA8\xAA\xE5\xB1\x8F");
        assert(resMac.monitors[0].name == "\xE6\xA8\xAA\xE5\xB1\x8F");

        // The peer is now the sole active endpoint. Its hardware name must
        // remain in the protocol, while Windows shows its local user label.
        winTopo.displays[0].isActive = false;
        macTopo.displays[0].isActive = true;
        auto const switched = PhysicalTopology::ResolvePhysicalTopology(
            winTopo, macTopo, "win-1", "mpc", "mac-1", "Mac", "macos", true, cfg, "windows");
        assert(switched.monitors.size() == 1u);
        auto const& monitor = switched.monitors[0];
        assert(monitor.name == "Mi Monitor");
        DisplayNameOverrides names("win-1");
        names.Add("w-1", winTopo.displays[0].name);
        assert(names.MonitorName(monitor.endpointKeys, false, monitor.name) == winTopo.displays[0].name);
        auto tileName = monitor.name;
        names.ApplyToTile("mac-1|M-1", tileName);
        assert(tileName == winTopo.displays[0].name);
        assert(monitor.name == "Mi Monitor");
    }
}

void TestSharedDisplayNames()
{
    using namespace PhysicalTopology;
    using PeerProtocol::NormalizeSharedDisplayName;
    std::string full;
    for (int i = 0; i < 16; ++i) full += "\xf0\xa0\x80\x80";
    assert(NormalizeSharedDisplayName("\t" + full + "\r\n") == full);
    assert(!NormalizeSharedDisplayName(full + "x"));
    for (auto bad : {"", " \t", "A\nB", "A&B", "A'B", "<A>", "A\xff", "A\xe2\x80\xa8"})
        assert(!NormalizeSharedDisplayName(bad));

    PeerProtocol::PhysicalTopologyConfig cfg;
    cfg.revision = 5;
    cfg.updatedAtMs = 123;
    cfg.originHostId = "mac";
    cfg.manualAttributionOnly = true;
    auto& group = cfg.mergedGroups.emplace_back();
    group.groupId = "shared";
    group.endpointKeys = {"win|W", "mac|long-hardware-endpoint-key"};
    assert(PeerProtocol::SerializePhysicalTopologyConfig(cfg).find("sharedName") == std::string::npos);
    for (auto json : {R"({"groupId":"shared"})", R"({"groupId":"shared","sharedName":123})",
                      R"({"groupId":"shared","sharedName":"A&B"})"})
    {
        auto value = PeerProtocol::Json::Parse(json);
        assert(value);
        auto parsed = PeerProtocol::ParsePhysicalMergedGroup(*value);
        assert(parsed && parsed->groupId == group.groupId && !parsed->sharedName && !parsed->sharedNameUpdatedAtMs);
    }

    PeerProtocol::PeerHostTopology win, mac;
    win.hostId = "win";
    mac.hostId = "mac";
    auto& w = win.displays.emplace_back();
    w.displayKey = "W";
    w.name = "Windows";
    w.isActive = false;
    auto& m = mac.displays.emplace_back();
    m.displayKey = "long-hardware-endpoint-key";
    m.name = "Mi Monitor";
    m.isActive = true;
    auto resolve = [&](auto const& config, bool fromWin) {
        return fromWin
            ? ResolvePhysicalTopology(win, mac, "win", "mpc", "mac", "Mac", "macos", true, config)
            : ResolvePhysicalTopology(mac, win, "mac", "Mac", "win", "mpc", "windows", true, config, "macos");
    };
    auto const old = resolve(cfg, true);
    assert(old.monitors.size() == 1 && !old.monitors[0].sharedName);
    auto const& mon = old.monitors[0];
    auto const next = WithSharedDisplayName(cfg, mon, " Desk (2) ", "win", 99);
    assert(next && !group.sharedName);
    auto expected = cfg;
    expected.mergedGroups[0].sharedName = "Desk (2)";
    expected.mergedGroups[0].sharedNameUpdatedAtMs = 99;
    assert(*next == expected);
    auto const wire = PeerProtocol::SerializePhysicalTopologyConfig(*next);
    assert(wire.find(R"("sharedName":)") != std::string::npos);
    auto const decoded = PeerProtocol::ParsePhysicalTopologyConfig(wire);
    assert(decoded && *decoded == *next);

    for (bool winActive : {false, true})
    {
        w.isActive = winActive;
        m.isActive = !winActive;
        for (bool fromWin : {false, true})
        {
            auto const result = resolve(*decoded, fromWin);
            assert(result.monitors.size() == 1);
            auto const& screen = result.monitors.front();
            assert(screen.sharedName == "Desk (2)" && screen.name == "Desk (2)");
            DisplayNameOverrides names(fromWin ? "win" : "mac");
            names.Add(screen.localDisplayKey, "Old local");
            names.Add("topology:" + screen.stableKey, "Old topology");
            names.Bind(screen);
            auto const* local = names.FindLocal(screen.localDisplayKey);
            assert(local && *local == "Desk (2)");
            assert(names.MonitorName(screen.endpointKeys, false, screen.name) == "Desk (2)");
            for (auto const& endpoint : screen.endpointKeys)
            {
                std::string title = "Old";
                names.ApplyToTile(endpoint, title);
                assert(title == "Desk (2)");
            }
        }
    }
    assert(w.name == "Windows" && m.name == "Mi Monitor");

    auto legacy = cfg;
    std::reverse(legacy.mergedGroups[0].endpointKeys.begin(), legacy.mergedGroups[0].endpointKeys.end());
    legacy.mergedGroups[0].activePortId = "other-input";
    assert(PreserveSharedDisplayNames(*next, legacy));
    assert(legacy.mergedGroups[0].sharedName == "Desk (2)" && legacy.mergedGroups[0].sharedNameUpdatedAtMs == 99);
    assert(legacy.mergedGroups[0].activePortId == "other-input");
    legacy.mergedGroups[0].sharedName = "New";
    legacy.mergedGroups[0].sharedNameUpdatedAtMs = 100;
    assert(!PreserveSharedDisplayNames(*next, legacy));
    assert(legacy.mergedGroups[0].sharedName == "New");
    auto rewired = cfg;
    rewired.mergedGroups[0].endpointKeys[1] = "mac|Other";
    assert(!PreserveSharedDisplayNames(*next, rewired));
    assert(!rewired.mergedGroups[0].sharedName);
    assert(!WithSharedDisplayName(rewired, mon, "Desk", "win", 200));
    auto ambiguous = cfg;
    ambiguous.mergedGroups.push_back(group);
    assert(!WithSharedDisplayName(ambiguous, mon, "Desk", "win", 200));
    ambiguous.mergedGroups[1].groupId = "other";
    assert(!WithSharedDisplayName(ambiguous, mon, "Desk", "win", 200));
    assert(!PreserveSharedDisplayNames(*next, ambiguous));
    assert(!ambiguous.mergedGroups[0].sharedName);
    assert(!WithSharedDisplayName(cfg, mon, "bad&name", "win", 200));
    assert(!WithSharedDisplayName(cfg, mon, "Desk", "unrelated", 200));
    auto temporary = mon;
    temporary.stableKey = "hard:shared";
    assert(!WithSharedDisplayName(cfg, temporary, "Desk", "win", 200));
    auto builtin = mon;
    builtin.builtin = true;
    assert(!WithSharedDisplayName(cfg, builtin, "Desk", "win", 200));
    // A confirmed cable can prove participation without a live Windows endpoint.
    auto detached = cfg;
    detached.mergedGroups[0].endpointKeys.erase(detached.mergedGroups[0].endpointKeys.begin());
    auto peerOnly = mon;
    peerOnly.endpointKeys = detached.mergedGroups[0].endpointKeys;
    peerOnly.localDisplayKey.clear();
    peerOnly.ports.clear();
    auto& cable = peerOnly.ports.emplace_back();
    cable.hostId = "win";
    assert(!WithSharedDisplayName(detached, peerOnly, "Desk", "win", 200));
    cable.confirmed = true;
    assert(WithSharedDisplayName(detached, peerOnly, "Desk", "win", 200));
}

void TestSharedNameWireClock()
{
    PeerProtocol::PhysicalMergedGroup group;
    group.groupId = "group";
    group.endpointKeys = {"win|w", "mac|m"};
    group.sharedNameUpdatedAtMs = 12;
    assert(!PeerProtocol::ToJson(group).Get("sharedNameUpdatedAtMs"));
    group.sharedName = "Desk";
    for (auto const invalid : {"null", "true", R"("5")", "-1", "0", "3.5", "9007199254740992"})
    {
        auto json = std::string(R"({"groupId":"group","sharedName":"Desk","sharedNameUpdatedAtMs":)") + invalid + "}";
        auto value = PeerProtocol::Json::Parse(json);
        assert(value);
        auto parsed = PeerProtocol::ParsePhysicalMergedGroup(*value);
        assert(parsed && parsed->sharedName == "Desk" && parsed->sharedNameUpdatedAtMs == 0);
    }
    group.sharedNameUpdatedAtMs = PeerProtocol::kMaxSharedNameTime + 1;
    assert(!PeerProtocol::ToJson(group).Get("sharedNameUpdatedAtMs"));
    group.sharedNameUpdatedAtMs = 0;
    auto const legacy = PeerProtocol::ParsePhysicalMergedGroup(PeerProtocol::ToJson(group));
    assert(legacy && *legacy == group);
    group.sharedNameUpdatedAtMs = PeerProtocol::kMaxSharedNameTime;
    PeerProtocol::UnifiedWorkspaceLayout layout;
    layout.physicalTopology.emplace().mergedGroups.push_back(group);
    assert(!PeerProtocol::ToJson(layout).Get("sharedNamesOnly"));
    auto old = PeerProtocol::ParseUnifiedWorkspaceLayout(R"({"displays":[]})");
    assert(old && !old->sharedNamesOnly);
    auto malformed = PeerProtocol::ParseUnifiedWorkspaceLayout(R"({"displays":[],"sharedNamesOnly":1})");
    assert(malformed && !malformed->sharedNamesOnly);
    layout.sharedNamesOnly = true;
    auto wire = PeerProtocol::SerializeUnifiedWorkspaceLayout(layout);
    auto decoded = PeerProtocol::ParseUnifiedWorkspaceLayout(wire);
    assert(decoded && *decoded == layout);
}

void TestSharedNameConvergence()
{
    using namespace PhysicalTopology;
    PeerProtocol::PhysicalTopologyConfig base;
    base.revision = 4;
    base.updatedAtMs = 120;
    base.originHostId = "win";
    base.manualAttributionOnly = true;
    for (std::string const id : {"A", "B"})
    {
        auto& group = base.mergedGroups.emplace_back();
        group.groupId = id;
        group.endpointKeys = {"win|" + id, "mac|" + id};
    }
    auto panel = [&](size_t i) {
        ResolvedPhysicalMonitor mon;
        mon.merged = true;
        mon.groupId = base.mergedGroups[i].groupId;
        mon.stableKey = "grp:" + *mon.groupId;
        mon.endpointKeys = base.mergedGroups[i].endpointKeys;
        return mon;
    };
    // Independent offline edits must converge even at identical wiring versions.
    auto win = WithSharedDisplayName(base, panel(0), "Left", "win", 200);
    auto mac = WithSharedDisplayName(base, panel(1), "Right", "mac", 210);
    assert(win && mac && !ShouldAcceptPhysicalTopology(*win, *mac) && !ShouldAcceptPhysicalTopology(*mac, *win));
    auto winMerged = *win;
    auto macMerged = *mac;
    assert(PreserveSharedDisplayNames(*mac, winMerged));
    assert(PreserveSharedDisplayNames(*win, macMerged));
    assert(winMerged == macMerged && winMerged.mergedGroups[0].sharedName == "Left"
        && winMerged.mergedGroups[1].sharedName == "Right");
    assert(!PreserveSharedDisplayNames(*mac, winMerged));
    // Same millisecond, different UTF-8 byte sequences. Never use locale collation.
    auto tie = WithSharedDisplayName(base, panel(0), "左", "mac", 200);
    assert(tie && !PreserveSharedDisplayNames(*win, *tie));
    assert(PreserveSharedDisplayNames(*tie, *win) && *win == *tie);
    assert(win->mergedGroups[0].sharedName == "左");
    auto backwards = WithSharedDisplayName(*win, panel(0), "A", "win", 30);
    assert(backwards && backwards->mergedGroups[0].sharedNameUpdatedAtMs == 201);
    assert(PreserveSharedDisplayNames(*backwards, *win) && *win == *backwards);
    assert(WithSharedDisplayName(*win, panel(0), "A", "win", 500) == win);
    auto minimum = WithSharedDisplayName(base, panel(0), "First", "win", 0);
    assert(minimum && minimum->mergedGroups[0].sharedNameUpdatedAtMs == 2);
    win->mergedGroups[0].sharedNameUpdatedAtMs = PeerProtocol::kMaxSharedNameTime;
    assert(!WithSharedDisplayName(*win, panel(0), "Different", "win", 300));
    // A newer wiring update can switch inputs without reverting a label or
    // having the disconnected writer restore a stale active input.
    auto switched = base;
    switched.revision++;
    switched.mergedGroups[0].activePortId = "mac-hdmi";
    assert(PreserveSharedDisplayNames(winMerged, switched));
    assert(switched.revision == 5 && switched.mergedGroups[0].activePortId == "mac-hdmi");
    assert(switched.mergedGroups[0].sharedName == "Left");
}

void TestWindowsDisplayNames()
{
    assert(!NormalizeDisplayName("  \t\n"));
    assert(!NormalizeDisplayName("A&B"));
    assert(!NormalizeDisplayName("A\tB"));
    assert(!NormalizeDisplayName("A\xc2\x85"));
    assert(!NormalizeDisplayName("A\xe2\x80\xa8"));
    assert(!NormalizeDisplayName("A\xe2\x80\xa9"));
    assert(!NormalizeDisplayName("0123456789abcdefg"));
    std::string const supplementary = "\xF0\xA0\x80\x80";
    std::string full;
    for (int i = 0; i < 16; ++i) full += supplementary;
    assert(NormalizeDisplayName(" " + full + " ") == full);
    assert(!NormalizeDisplayName(full + "x"));

    DisplayNameOverrides names("win");
    names.Add("builtin", "Laptop");
    names.Add("A", "Desk");
    std::string beforeTopology = "Old";
    names.ApplyToTile("win|A", beforeTopology);
    assert(beforeTopology == "Desk");
    assert(names.MonitorName({"mac|A"}, false, "Peer") == "Peer");
    assert(names.MonitorName({"mac|panel"}, true, "Peer") == "Peer");
    assert(names.MonitorName({"win|panel"}, true, "Panel") == "Laptop");
    assert(names.MonitorName({"win|B"}, false, "Mi Monitor (2)") == "Mi Monitor (2)");
    assert(names.MonitorName({"win|A"}, false, "Desk (2025)") == "Desk");
    assert(names.MonitorName({"win|A"}, false, "Desk (1)") == "Desk (1)");

    ArrangementController ctrl;
    MockArrangementHost host;
    auto base = TwoDisplayBase();
    base[0].id = "win|A";
    base[1].id = "mac|B";
    auto initial = ctrl.SyncFromHost(base, true, false, false, false, true);
    auto const tileId = initial.tiles[1].id;
    assert(ctrl.HandleCommand(MakeCmd("layout.move", tileId, PackDelta(0, 50)), host) == "ok");
    auto moved = ctrl.SyncFromHost(ctrl.Placements(), true, false, false, false, true);
    for (auto& tile : moved.tiles) names.ApplyToTile(tile.stableKey, tile.name);
    assert(moved.tiles[0].name == "Desk (1)" && moved.tiles[1].name == "Secondary");
    assert(ctrl.CanUndo() && moved.tiles[1].id == tileId);
    assert(ctrl.HandleCommand(MakeCmd("layout.undo"), host) == "ok");
    assert(ctrl.Placements() == base);
}

void TestDetachedDisplayRename()
{
    constexpr uint32_t handle = kTopologyRenameFlag | 37u;
    std::string full;
    for (int i = 0; i < 16; ++i) full += "\xf0\xa0\x80\x80";
    CommandJson cmd{ kProtocolVersion, 2, 1, handle, 0, "profileName", 0, full };
    auto encoded = BuildCommandJson(cmd);
    assert(encoded && encoded->size() <= kMaxGpuiCommandJsonBytes);
    auto parsed = ParseCommandJson(*encoded);
    assert(parsed && parsed->key == handle && parsed->request == 0 && parsed->text == full);
    assert(NormalizeDisplayName(parsed->text) == full);

    std::unordered_map<uint32_t, std::string> keys{{37u, "grp:shared"}};
    std::unordered_map<uint32_t, uint32_t> screens{{37u, 0u}};
    PhysicalTopology::ResolvedPhysicalTopology topology;
    auto& m = topology.monitors.emplace_back();
    m.stableKey = "grp:shared";
    m.name = "Mi Monitor";
    m.endpointKeys = {"mac|M"};
    auto rename = [&] { return DetachedRenameTarget(handle, keys, screens, topology, "win"); };
    assert(!rename()); // peer only
    auto& port = m.ports.emplace_back();
    port.hostId = "win";
    assert(!rename()); // unconfirmed hint
    port.confirmed = true;
    auto fallback = rename();
    assert(fallback && fallback->localKey.empty() && fallback->topologyKey == "topology:grp:shared");
    std::unordered_map<std::string, std::string> aliases;
    fallback->Set(aliases, "Shared");
    auto snapshot = [&] {
        DisplayNameOverrides names("win");
        for (auto const& [key, value] : aliases) names.Add(key, value);
        names.Bind(m);
        return names;
    };
    auto names = snapshot();
    assert(names.MonitorName(m.endpointKeys, false, m.name) == "Shared");
    std::string tile = "Old";
    names.ApplyToTile("mac|M", tile);
    assert(tile == "Shared");
    m.endpointKeys.push_back("win|W");
    m.localDisplayKey = "W";
    screens[37] = 16u;
    assert(!rename()); // a live screen must use its own handle
    names = snapshot();
    assert(names.FindLocal("W") && *names.FindLocal("W") == "Shared");
    DisplayAliasTarget{"topology:grp:shared", "W"}.Set(aliases, "Online");
    assert(!aliases.contains("topology:grp:shared"));
    assert(snapshot().MonitorName(m.endpointKeys, false, m.name) == "Online");

    screens[37] = 0u;
    m.localDisplayKey.clear();
    auto stored = rename();
    assert(stored && stored->localKey == "W");
    stored->Set(aliases, "Detached");
    assert(aliases.size() == 1 && aliases.at("W") == "Detached");
    m.endpointKeys = {"mac|M"};
    port.endpointKey = "win|w";
    assert(rename()->localKey == "w");
    assert(snapshot().MonitorName(m.endpointKeys, false, m.name) == "Detached");
    m.endpointKeys.push_back("win|X");
    assert(rename()->localKey.empty()); // ambiguous local keys cannot overwrite either display
    m.builtin = true;
    assert(!rename());
    m.builtin = false;
    m.stableKey = "grp:replacement";
    assert(!rename());
    keys.clear();
    assert(!rename());
}

void TestConsecutiveSwitchesPreserveCalibratedLayoutWithoutEdidKick()
{
    std::string const winId = "win-host";
    std::string const macId = "mac-host";

    PeerProtocol::PhysicalTopologyConfig cfg{};
    cfg.revision = 10;
    {
        PeerProtocol::PhysicalMergedGroup g{};
        g.groupId = "grp-land";
        g.endpointKeys = { macId + "|mac-land", winId + "|win-land" };
        g.activePortId = "p-win-land";
        g.ports = {
            PeerProtocol::PhysicalPortEntry{ "p-mac-land", "hdmi", "HDMI", macId, macId + "|mac-land", true, true },
            PeerProtocol::PhysicalPortEntry{ "p-win-land", "dp", "DP", winId, winId + "|win-land", true, true },
        };
        cfg.mergedGroups.push_back(std::move(g));
    }
    {
        PeerProtocol::PhysicalMergedGroup g{};
        g.groupId = "grp-port";
        g.endpointKeys = { macId + "|mac-port", winId + "|win-port" };
        g.activePortId = "p-win-port";
        g.ports = {
            PeerProtocol::PhysicalPortEntry{ "p-mac-port", "dp", "DP", macId, macId + "|mac-port", true, true },
            PeerProtocol::PhysicalPortEntry{ "p-win-port", "hdmi", "HDMI", winId, winId + "|win-port", true, true },
        };
        cfg.mergedGroups.push_back(std::move(g));
    }

    auto makeDesc = [](std::string key, std::string pnp, double x, double y, double w, double h,
                       double mmW, double mmH, int rot, bool builtin, bool primary) {
        PeerProtocol::PeerDisplayDescriptor d{};
        d.displayKey = std::move(key);
        d.name = d.displayKey;
        d.pnpId = std::move(pnp);
        d.serialNumber = builtin ? 1u : 0u;
        d.boundsX = x;
        d.boundsY = y;
        d.boundsW = w;
        d.boundsH = h;
        d.pixelWidth = static_cast<int>(w);
        d.pixelHeight = static_cast<int>(h);
        d.scaleFactor = builtin ? 2.0 : 1.5;
        d.rotationDegrees = rot;
        d.orientedWidthMm = mmW;
        d.orientedHeightMm = mmH;
        d.isActive = true;
        d.isBuiltin = builtin;
        d.isPrimary = primary;
        d.isSmartMonitor = !builtin;
        return d;
    };

    auto findDisp = [](PeerProtocol::UnifiedWorkspaceLayout const& l, std::string const& host, std::string const& key)
        -> PeerProtocol::UnifiedDisplayPlacement const* {
        for (auto const& d : l.displays)
            if (d.hostId == host && d.displayKey == key) return &d;
        return nullptr;
    };

    PeerProtocol::PeerHostTopology winInit{};
    winInit.hostId = winId;
    winInit.hostName = "PC";
    winInit.os = "windows";
    winInit.activeDisplayCount = 2;
    winInit.displays = {
        makeDesc("win-port", "XMI27B3", 0, 0, 2160, 3840, 336.0, 597.0, 90, false, true),
        makeDesc("win-land", "XMI27B3", 2160, 450, 3840, 2160, 597.0, 336.0, 0, false, false),
    };
    PeerProtocol::PeerHostTopology macInit{};
    macInit.hostId = macId;
    macInit.hostName = "Mac";
    macInit.os = "macos";
    macInit.activeDisplayCount = 1;
    macInit.displays = {
        makeDesc("mac-builtin", "APPA04E", 0, 0, 1512, 982, 301.2, 195.6, 0, true, true),
    };

    PeerProtocol::UnifiedWorkspaceLayout layout{};
    layout.v = PeerProtocol::kProtocolVersion;
    layout.updatedAtMs = 10000;
    layout.updatedByHostId = macId;
    layout.physicalTopology = cfg;
    layout.displays = {
        PeerLayout::UnifiedDetail::MakePlacementFromDescriptor(winInit, winInit.displays[0], -594.3, 495.2),
        PeerLayout::UnifiedDetail::MakePlacementFromDescriptor(winInit, winInit.displays[1], -258.3, 565.1),
        PeerLayout::UnifiedDetail::MakePlacementFromDescriptor(macInit, macInit.displays[0], 338.7, 699.2),
    };

    std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> remembered{
        { PeerProtocol::MakeRememberedDisplayOriginKey(winId, "win-port"), { -594.3, 495.2 } },
        { PeerProtocol::MakeRememberedDisplayOriginKey(winId, "win-land"), { -258.3, 565.1 } },
        { PeerProtocol::MakeRememberedDisplayOriginKey(macId, "mac-port"), { -598.5, 494.1 } },
        { PeerProtocol::MakeRememberedDisplayOriginKey(macId, "mac-land"), { -258.3, 565.1 } },
        { PeerProtocol::MakeRememberedDisplayOriginKey(macId, "mac-builtin"), { 338.7, 699.2 } },
    };

    // Switch 1: 横屏 Win -> Mac, macOS reports stale (-1920, -59) 1920x1080 alongside surviving Builtin.
    // Previously Windows ignored rememberedOrigins whenever Builtin survived and computed yMm=623.3 (+58.2mm error)!
    auto cfg1 = cfg;
    cfg1.mergedGroups[0].activePortId = "p-mac-land";
    PeerProtocol::PeerHostTopology win1 = winInit;
    win1.activeDisplayCount = 1;
    win1.displays.pop_back();
    PeerProtocol::PeerHostTopology mac1 = macInit;
    mac1.activeDisplayCount = 2;
    mac1.displays.push_back(makeDesc("mac-land", "XMI27B3", -1920, -59, 1920, 1080, 598.4, 340.8, 0, false, false));

    layout = PeerLayout::SynthesizeOrMergeUnifiedLayout(layout, win1, mac1, 10000, false, &remembered, &cfg1);
    PeerProtocol::RecordRememberedDisplayOrigins(remembered, layout);
    auto const* s1Land = findDisp(layout, macId, "mac-land");
    auto const* s1Port = findDisp(layout, winId, "win-port");
    auto const* s1Built = findDisp(layout, macId, "mac-builtin");
    assert(s1Land && s1Port && s1Built);
    assert(std::fabs(s1Land->xMm - (-258.3)) < 0.2);
    assert(std::fabs(s1Land->yMm - 565.1) < 0.2); // Must NOT jump to 623.3 or be kicked out of sandwich!
    assert(std::fabs(s1Port->xMm - (-594.3)) < 0.2);
    assert(std::fabs(s1Built->xMm - 338.7) < 0.2);

    // Switch 2: 竖屏 Win -> Mac (Windows drops to 0 active; Mac brings up mac-port on wrong OS side)
    auto cfg2 = cfg1;
    cfg2.mergedGroups[1].activePortId = "p-mac-port";
    PeerProtocol::PeerHostTopology win2 = win1;
    win2.activeDisplayCount = 0;
    win2.displays.clear();
    PeerProtocol::PeerHostTopology mac2 = mac1;
    mac2.activeDisplayCount = 3;
    mac2.displays.push_back(makeDesc("mac-port", "XMI27B3", 1512, 0, 1440, 2560, 340.8, 598.4, 90, false, false));

    layout = PeerLayout::SynthesizeOrMergeUnifiedLayout(layout, win2, mac2, 10000, false, &remembered, &cfg2);
    PeerProtocol::RecordRememberedDisplayOrigins(remembered, layout);
    auto const* s2Port = findDisp(layout, macId, "mac-port");
    auto const* s2Land = findDisp(layout, macId, "mac-land");
    auto const* s2Built = findDisp(layout, macId, "mac-builtin");
    assert(s2Port && s2Land && s2Built);
    assert(std::fabs(s2Port->xMm - (-594.3)) < 0.2); // shared-slot sync: sibling follows the authoritative slot
    assert(std::fabs(s2Land->xMm - (-258.3)) < 0.2);
    assert(std::fabs(s2Built->xMm - 338.7) < 0.2);

    // Switch 3: Both monitors return to Windows with scrambled Windows CCD bounds (win-land on left of win-port)
    auto cfg3 = cfg;
    PeerProtocol::PeerHostTopology win3 = winInit;
    win3.displays[0].boundsX = 3840;
    win3.displays[0].boundsY = 0;
    win3.displays[1].boundsX = 0;
    win3.displays[1].boundsY = 0;
    layout = PeerLayout::SynthesizeOrMergeUnifiedLayout(layout, win3, macInit, 10000, false, &remembered, &cfg3);
    auto const* s3Port = findDisp(layout, winId, "win-port");
    auto const* s3Land = findDisp(layout, winId, "win-land");
    auto const* s3Built = findDisp(layout, macId, "mac-builtin");
    assert(s3Port && s3Land && s3Built);
    // Shared-slot sync keeps the physical CENTER of each canonical slot (EDID 336.0 vs 340.8mm differs only by half the delta).
    assert(std::fabs(s3Port->xMm - (-591.9)) < 0.2);
    assert(std::fabs(s3Port->yMm - 495.9) < 0.2);
    assert(std::fabs(s3Land->xMm - (-258.3)) < 0.2);
    assert(std::fabs(s3Land->yMm - 565.1) < 0.2);
    assert(std::fabs(s3Built->xMm - 338.7) < 0.2);

    // Projected Windows OS origins restore win-port on the left and win-land on the right!
    std::vector<PeerLayout::OsDisplayTarget> winTargets{
        { "win-port", "XMI27B3", 0u, 2160, 3840, true },
        { "win-land", "XMI27B3", 0u, 3840, 2160, false },
    };
    auto winProj = PeerLayout::ProjectHostDisplaysToOsOrigins(layout, winId, winTargets);
    assert(winProj.size() == 2u);
    int portX = 0, landX = 0;
    for (auto const& p : winProj)
    {
        if (p.displayKey == "win-port") portX = p.osX;
        if (p.displayKey == "win-land") landX = p.osX;
    }
    assert(portX == 0 && landX == 2160);
}

void TestRememberedOriginsSyncTwoStepSwitchAndOrientationGuard()
{
    std::string const macId = "mac-2s";
    std::string const winId = "win-2s";
    PeerProtocol::PhysicalTopologyConfig topo{};
    topo.revision = 8;
    PeerProtocol::PhysicalMergedGroup grp{};
    grp.groupId = "grp-shared";
    grp.endpointKeys = { macId + "|mac-shared", winId + "|win-shared" };
    grp.activePortId = "p-win";
    grp.ports = {
        PeerProtocol::PhysicalPortEntry{ "p-mac", "dp", "DP", macId, macId + "|mac-shared", true, true },
        PeerProtocol::PhysicalPortEntry{ "p-win", "hdmi", "HDMI", winId, winId + "|win-shared", true, true },
    };
    topo.mergedGroups.push_back(grp);

    auto makeDesc = [](std::string const& key, double w, double h, double mmW, double mmH, int rot, bool primary) {
        PeerProtocol::PeerDisplayDescriptor d{};
        d.displayKey = key;
        d.name = key;
        d.pnpId = "XMI27B3";
        d.serialNumber = 0;
        d.boundsX = 0;
        d.boundsY = 0;
        d.boundsW = w;
        d.boundsH = h;
        d.pixelWidth = static_cast<int>(w);
        d.pixelHeight = static_cast<int>(h);
        d.scaleFactor = 1.5;
        d.rotationDegrees = rot;
        d.orientedWidthMm = mmW;
        d.orientedHeightMm = mmH;
        d.isActive = true;
        d.isPrimary = primary;
        d.isSmartMonitor = true;
        return d;
    };

    std::string const macKey = PeerProtocol::MakeRememberedDisplayOriginKey(macId, "mac-shared");
    std::string const winKey = PeerProtocol::MakeRememberedDisplayOriginKey(winId, "win-shared");

    // 1) RecordRememberedDisplayOrigins (shared-slot contract): the inactive sibling is NEVER erased,
    //    it follows the authoritative slot center-aligned and keeps its own size.
    std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> origins{
        { winKey, { -594.3, 495.2, 100, 336.0, 597.0 } },
        { macKey, { -598.5, 494.1, 90, 340.8, 598.4 } },
    };
    PeerProtocol::PeerHostTopology winPortTopo{};
    winPortTopo.hostId = winId;
    winPortTopo.hostName = "PC";
    winPortTopo.os = "windows";
    winPortTopo.activeDisplayCount = 1;
    winPortTopo.displays = { makeDesc("win-shared", 2160, 3840, 336.0, 597.0, 90, true) };

    PeerProtocol::UnifiedWorkspaceLayout fineLayout{};
    fineLayout.v = PeerProtocol::kProtocolVersion;
    fineLayout.updatedAtMs = 150;
    fineLayout.updatedByHostId = winId;
    fineLayout.displays = {
        PeerLayout::UnifiedDetail::MakePlacementFromDescriptor(winPortTopo, winPortTopo.displays[0], -594.3, 495.2)
    };
    PeerProtocol::RecordRememberedDisplayOrigins(origins, fineLayout, &topo);
    assert(origins.find(macKey) != origins.end());
    assert(origins.at(winKey).updatedAtMs == 150);
    assert(std::fabs(origins.at(macKey).xMm - (-596.7)) < 0.1);
    assert(std::fabs(origins.at(macKey).yMm - 494.5) < 0.1);
    assert(origins.at(macKey).widthMm == 340.8 && origins.at(macKey).heightMm == 598.4);

    // 2) updatedAtMs <= 0 and unchanged coordinates preserves previous updatedAtMs
    fineLayout.updatedAtMs = 0;
    PeerProtocol::RecordRememberedDisplayOrigins(origins, fineLayout, &topo);
    assert(origins.at(winKey).updatedAtMs == 150);

    // 3) ownMoved > 1mm: sibling is never evicted, it follows the moved slot
    fineLayout.updatedAtMs = 200;
    fineLayout.displays[0].xMm = -584.3;
    PeerProtocol::RecordRememberedDisplayOrigins(origins, fineLayout, &topo);
    assert(origins.find(macKey) != origins.end());
    assert(std::fabs(origins.at(macKey).xMm - (-586.7)) < 0.1);
    assert(origins.at(macKey).updatedAtMs == 200);

    // 4) Stale sibling > 15mm is re-synced (not evicted)
    origins[winKey] = { -594.3, 495.2, 100, 336.0, 597.0 };
    origins[macKey] = { -855.3, 494.1, 90, 340.8, 598.4 };
    fineLayout.updatedAtMs = 250;
    fineLayout.displays[0].xMm = -594.3;
    PeerProtocol::RecordRememberedDisplayOrigins(origins, fineLayout, &topo);
    assert(origins.find(macKey) != origins.end());
    assert(std::fabs(origins.at(macKey).xMm - (-596.7)) < 0.1);

    // 5) Different-orientation sibling is kept, re-oriented to the authoritative rotation (strict custody:
    //    rotation force-synced, physical size parity flipped, center-aligned)
    PeerProtocol::PeerHostTopology winLandTopo = winPortTopo;
    winLandTopo.displays = { makeDesc("win-shared", 3840, 2160, 600.0, 340.0, 0, true) };
    PeerProtocol::UnifiedWorkspaceLayout landLayout{};
    landLayout.v = PeerProtocol::kProtocolVersion;
    landLayout.updatedAtMs = 260;
    landLayout.updatedByHostId = winId;
    landLayout.displays = {
        PeerLayout::UnifiedDetail::MakePlacementFromDescriptor(winLandTopo, winLandTopo.displays[0], 0.0, 0.0)
    };
    origins = {
        { winKey, { 0.0, 0.0, 100, 600.0, 340.0 } },
        { macKey, { 130.0, -130.0, 90, 340.0, 600.0 } }, // same center (300, 170)
    };
    PeerProtocol::RecordRememberedDisplayOrigins(origins, landLayout, &topo);
    assert(origins.find(macKey) != origins.end());
    assert(origins.at(macKey).rotationDegrees == 0);
    assert(origins.at(macKey).widthMm == 600.0 && origins.at(macKey).heightMm == 340.0);
    assert(std::fabs(origins.at(macKey).xMm - 0.0) < 0.1 && std::fabs(origins.at(macKey).yMm - 0.0) < 0.1); // same center (300, 170)

    // 6) Pruning > 32 entries protects active keys and evicts oldest inactive entries
    origins.clear();
    for (int i = 0; i < 35; ++i)
    {
        origins["old#d" + std::to_string(i)] = { static_cast<double>(i), 0.0, 1000 + i, 0.0, 0.0 };
    }
    landLayout.updatedAtMs = 0;
    PeerProtocol::RecordRememberedDisplayOrigins(origins, landLayout, nullptr);
    assert(origins.size() == PeerProtocol::kMaxRememberedDisplayOrigins);
    assert(origins.find(winKey) != origins.end());
    assert(origins.find("old#d0") == origins.end());

    // 7) Two-step switch (liveSib == nullptr): newer remSib > 15mm heals stale ownRem with center alignment
    PeerProtocol::PeerHostTopology macLandTopo{};
    macLandTopo.hostId = macId;
    macLandTopo.hostName = "Mac";
    macLandTopo.os = "macos";
    macLandTopo.activeDisplayCount = 1;
    macLandTopo.displays = { makeDesc("mac-shared", 1920, 1080, 598.4, 340.8, 0, true) };
    std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> newerSibOrigins{
        { macKey, { -855.3, 500.0, 100, 598.4, 340.8 } },
        { winKey, { -598.5, 495.2, 200, 597.0, 336.0 } },
    };
    auto healed = PeerLayout::SynthesizeOrMergeUnifiedLayout(
        std::nullopt, macLandTopo, std::nullopt, 300, false, &newerSibOrigins, &topo);
    assert(healed.displays.size() == 1u);
    assert(std::fabs(healed.displays[0].xMm - (-599.2)) < 0.2);
    assert(std::fabs(healed.displays[0].yMm - 492.8) < 0.2);

    // 8) <= 15mm difference preserves ownRem even when sibling timestamp is newer
    PeerProtocol::PeerHostTopology macPortTopo = macLandTopo;
    macPortTopo.displays = { makeDesc("mac-shared", 1440, 2560, 336.0, 597.0, 90, true) };
    std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> fineOrigins{
        { macKey, { -594.3, 495.2, 100, 336.0, 597.0 } },
        { winKey, { -598.5, 494.1, 200, 340.8, 598.4 } },
    };
    auto keptFine = PeerLayout::SynthesizeOrMergeUnifiedLayout(
        std::nullopt, macPortTopo, std::nullopt, 310, false, &fineOrigins, &topo);
    assert(std::fabs(keptFine.displays[0].xMm - (-594.3)) < 0.1);

    // 9) Orientation mismatch (transient wrong rotation): a portrait canonical sibling anchors the landscape
    //    display at the sibling's canonical slot CENTER instead of degrading to .osInferred (0, 0).
    std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> mismatchOrigins{
        { winKey, { -999.0, 123.0, 400, 336.0, 597.0 } },
    };
    auto guarded = PeerLayout::SynthesizeOrMergeUnifiedLayout(
        std::nullopt, macLandTopo, std::nullopt, 450, false, &mismatchOrigins, &topo);
    assert(std::fabs(guarded.displays[0].xMm - (-1130.2)) < 0.2);
    assert(std::fabs(guarded.displays[0].yMm - 251.1) < 0.2);
}


void TestCanonicalConstantsWireSharedSlotAndZeroKick()
{
    std::string const macId = "mac-cc";
    std::string const winId = "win-cc";
    PeerProtocol::PhysicalTopologyConfig topo{};
    topo.revision = 3;
    PeerProtocol::PhysicalMergedGroup grp{};
    grp.groupId = "grp-cc";
    grp.endpointKeys = { macId + "|mac-cc-port", winId + "|win-cc-port" };
    grp.activePortId = "p-win";
    grp.ports = {
        PeerProtocol::PhysicalPortEntry{ "p-mac", "dp", "DP", macId, macId + "|mac-cc-port", true, true },
        PeerProtocol::PhysicalPortEntry{ "p-win", "hdmi", "HDMI", winId, winId + "|win-cc-port", true, true },
    };
    topo.mergedGroups.push_back(grp);
    std::string const winKey = PeerProtocol::MakeRememberedDisplayOriginKey(winId, "win-cc-port");
    std::string const macKey = PeerProtocol::MakeRememberedDisplayOriginKey(macId, "mac-cc-port");

    // 1) Wire: canonicalOrigins + rotationDegrees round-trip; absent when unset/empty
    PeerProtocol::UnifiedWorkspaceLayout wire{};
    wire.updatedAtMs = 5;
    PeerProtocol::UnifiedDisplayPlacement wd{};
    wd.hostId = winId;
    wd.displayKey = "win-cc-port";
    wire.displays.push_back(wd);
    assert(PeerProtocol::SerializeUnifiedWorkspaceLayout(wire).find("canonicalOrigins") == std::string::npos);
    wire.canonicalOrigins = std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm>{
        { winKey, { -293.0, -130.0, 100, 336.0, 597.0, 270 } },
        { macKey, { -293.5, -131.0, 100, 337.0, 599.0, -1 } },
    };
    auto const wireJson = PeerProtocol::SerializeUnifiedWorkspaceLayout(wire);
    auto const wireBack = PeerProtocol::ParseUnifiedWorkspaceLayout(wireJson);
    assert(wireBack.has_value() && wireBack->canonicalOrigins.has_value());
    assert(wireBack->canonicalOrigins->at(winKey).rotationDegrees == 270);
    assert(wireBack->canonicalOrigins->at(macKey).rotationDegrees == -1);
    assert(*wireBack == wire);

    // 2) Runtime read-only path never overwrites; authoritative path syncs the sibling without erasing it
    std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> origins{
        { winKey, { -293.0, -130.0, 100, 336.0, 597.0, 90 } },
        { macKey, { -294.0, -131.0, 100, 338.0, 599.0, 270 } },
    };
    auto const frozen = origins;
    PeerProtocol::UnifiedWorkspaceLayout moved{};
    moved.updatedAtMs = 200;
    PeerProtocol::UnifiedDisplayPlacement md{};
    md.hostId = winId;
    md.displayKey = "win-cc-port";
    md.xMm = -200.0;
    md.yMm = -50.0;
    md.widthMm = 336.0;
    md.heightMm = 597.0;
    md.rotationDegrees = 0;
    moved.displays.push_back(md);
    PeerProtocol::RecordInitialDisplayConstantsIfMissing(origins, moved, &topo);
    assert(origins == frozen);
    PeerProtocol::RecordAuthoritativeDisplayConstants(origins, moved, &topo, 300);
    assert(origins.count(macKey) == 1u);
    assert(std::fabs(origins.at(macKey).xMm - (-201.0)) < 0.1);
    // strict custody: the sibling's rotation follows the authoritative slot and its physical size is re-oriented
    assert(origins.at(macKey).rotationDegrees == 0 && origins.at(macKey).widthMm == 599.0 && origins.at(macKey).heightMm == 338.0);
    assert(origins.at(winKey).rotationDegrees == 0 && origins.at(winKey).updatedAtMs == 300);

    // 3) Zero-kick: a returning display that transiently reports the wrong orientation stays anchored on its
    //    canonical slot centre and is never pushed outward, even though it now overlaps the MacBook.
    auto makeDesc = [](std::string const& key, double w, double h, double mmW, double mmH, int rot, bool builtin) {
        PeerProtocol::PeerDisplayDescriptor d{};
        d.displayKey = key;
        d.name = key;
        d.pnpId = builtin ? "APPA04E" : "XMI27B3";
        d.serialNumber = builtin ? 1u : 77u;
        d.boundsW = w;
        d.boundsH = h;
        d.pixelWidth = static_cast<int>(w);
        d.pixelHeight = static_cast<int>(h);
        d.scaleFactor = 1.0;
        d.rotationDegrees = rot;
        d.orientedWidthMm = mmW;
        d.orientedHeightMm = mmH;
        d.isActive = true;
        d.isBuiltin = builtin;
        d.isPrimary = true;
        return d;
    };
    std::unordered_map<std::string, PeerProtocol::UnifiedDisplayOriginMm> canon{
        { winKey, { 0.0, 0.0, 100, 336.0, 597.0, 90 } },
    };
    PeerProtocol::PeerHostTopology winTransient{};
    winTransient.hostId = winId;
    winTransient.os = "windows";
    winTransient.activeDisplayCount = 1;
    winTransient.displays = { makeDesc("win-cc-port", 3840, 2160, 597.0, 336.0, 0, false) }; // wrong: 597x336 @ 0
    PeerProtocol::PeerHostTopology macOnly{};
    macOnly.hostId = macId;
    macOnly.os = "macos";
    macOnly.activeDisplayCount = 1;
    macOnly.displays = { makeDesc("mac-cc-builtin", 1512, 982, 301.2, 195.6, 0, true) };
    PeerProtocol::UnifiedWorkspaceLayout existing{};
    existing.updatedAtMs = 50;
    existing.displays = {
        PeerLayout::UnifiedDetail::MakePlacementFromDescriptor(macOnly, macOnly.displays[0], 340.0, 200.0),
    };
    auto synth = PeerLayout::SynthesizeOrMergeUnifiedLayout(existing, winTransient, macOnly, 60, false, &canon, &topo);
    PeerProtocol::UnifiedDisplayPlacement const* wp = nullptr;
    PeerProtocol::UnifiedDisplayPlacement const* mp = nullptr;
    for (auto const& d : synth.displays)
    {
        if (d.hostId == winId) wp = &d;
        if (d.hostId == macId) mp = &d;
    }
    assert(wp && mp);
    assert(std::fabs(wp->xMm + wp->widthMm * 0.5 - (0.0 + 336.0 * 0.5)) < 0.2);
    assert(std::fabs(wp->yMm + wp->heightMm * 0.5 - (0.0 + 597.0 * 0.5)) < 0.2);
    assert(std::fabs(mp->xMm - 340.0) < 0.1 && std::fabs(mp->yMm - 200.0) < 0.1);
}

} // namespace

int main()
{
    TestValidatePlacements();
    TestEdgeAndCenterlineSnapping();
    TestOverlapRejectionAndControllerUndo();
    TestCalibrationGuardsAndMiscCommands();
    TestSerializeArrangementSectionMatchesRustSchema();
    TestPeerProtocolEdidAndPhysicalTopologyRoundTrip();
    TestPhysicalTopologyEngineAndPeerLayoutDedup();
    TestWorkbenchPhysicalFrames();
    TestTopologyBridgeSerializationCommandsAndSizeBudget();
    TestPhysicalTopologyDualActiveNeedsChoiceAndManualToggleSync();
    TestPhysicalTopologyPanelControlFieldsAllStates();
    TestCanonicalPhysicalTopologyNamingAndOrdinalNumbering();
    TestSharedDisplayNames();
    TestSharedNameWireClock();
    TestSharedNameConvergence();
    TestWindowsDisplayNames();
    TestDetachedDisplayRename();
    TestConsecutiveSwitchesPreserveCalibratedLayoutWithoutEdidKick();
    TestRememberedOriginsSyncTwoStepSwitchAndOrientationGuard();
    TestCanonicalConstantsWireSharedSlotAndZeroKick();
    std::printf("ALL test_wave1_arrangement tests passed!\n");
    return 0;
}
