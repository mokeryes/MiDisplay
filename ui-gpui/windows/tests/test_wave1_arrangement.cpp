#include "bridge_arrangement.hpp"
#include "ipc_protocol.hpp"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>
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
    bool identifyResult{ true };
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

    bool IdentifyAllScreens() override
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
    host.identifyResult = false;
    assert(ctrl.HandleCommand(MakeCmd("layout.identify"), host) == "denied");
    host.identifyResult = true;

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

} // namespace

int main()
{
    TestValidatePlacements();
    TestEdgeAndCenterlineSnapping();
    TestOverlapRejectionAndControllerUndo();
    TestCalibrationGuardsAndMiscCommands();
    TestSerializeArrangementSectionMatchesRustSchema();
    std::printf("ALL test_wave1_arrangement tests passed!\n");
    return 0;
}
