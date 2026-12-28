#include "bridge_arrangement.hpp"
#include "ipc_protocol.hpp"

#include <algorithm>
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

bool ApproxEq(double a, double b, double eps = 1e-9)
{
    return std::abs(a - b) <= eps;
}

double PairOverlapX(const LayoutPlacementMm& a, const LayoutPlacementMm& b)
{
    return (std::min)(a.MaxX(), b.MaxX()) - (std::max)(a.xMm, b.xMm);
}

double PairOverlapY(const LayoutPlacementMm& a, const LayoutPlacementMm& b)
{
    return (std::min)(a.MaxY(), b.MaxY()) - (std::max)(a.yMm, b.yMm);
}

CommandJson MakeCommitCmd(std::vector<LayoutMoveEntry> moves, uint64_t request = 1u)
{
    CommandJson cmd{};
    cmd.version = kProtocolVersion;
    cmd.session = 1u;
    cmd.generation = 1u;
    cmd.key = 0u;
    cmd.request = request;
    cmd.op = "layout.commit";
    cmd.value = 0u;
    cmd.moves = std::move(moves);
    return cmd;
}

CommandJson MakeSimpleCmd(std::string_view op, uint32_t key = 0u, uint32_t value = 0u)
{
    CommandJson cmd{};
    cmd.version = kProtocolVersion;
    cmd.session = 1u;
    cmd.generation = 1u;
    cmd.key = key;
    cmd.request = 2u;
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
    bool applyResult{ true };

    int applyCalls{ 0 };
    bool lastApplyLocalSystem{ false };
    bool lastBroadcastToPeer{ false };
    std::vector<LayoutPlacementMm> committedLayout;

    std::string IdentifyAllScreens(std::vector<DisplayIdentify::Request> const&) override { return "ok"; }
    bool SetLocalSeamWarp(bool enabled) override { warpEnabled = enabled; return true; }
    bool StartCalibration() override { calibrationActive = true; calibrationInitiator = true; return true; }
    bool FinishCalibration() override { calibrationActive = false; calibrationInitiator = false; return true; }
    bool CancelCalibration() override { calibrationActive = false; calibrationInitiator = false; return true; }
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

void TestHeterogeneousSubMmSwapAndSingleStepUndo()
{
    ArrangementController ctrl;
    MockArrangementHost host;

    const std::vector<LayoutPlacementMm> initial = {
        LayoutPlacementMm{ "win:portrait", "win-host", "Portrait", 0u, 0.0, 0.0, 340.2, 599.3 },
        LayoutPlacementMm{ "mac:landscape", "mac-host", "Landscape", 1u, 340.2, 0.0, 599.3, 340.2 },
        LayoutPlacementMm{ "mac:laptop", "mac-host", "Laptop", 1u, 939.5, 144.0, 301.4, 196.2 },
    };

    auto dto = ctrl.SyncFromHost(initial, true, true, false, false, true);
    assert(dto.tiles.size() == 3u);
    assert(!dto.undo);
    const uint32_t idPortrait = dto.tiles[0].id;
    const uint32_t idLandscape = dto.tiles[1].id;
    const uint32_t idLaptop = dto.tiles[2].id;

    // Swap portrait and landscape in integer mm; laptop stays at rounded (940, 144).
    const auto commitCmd = MakeCommitCmd({
        LayoutMoveEntry{ idLandscape, 0, 0 },
        LayoutMoveEntry{ idPortrait, 599, 0 },
        LayoutMoveEntry{ idLaptop, 940, 144 },
    });
    assert(ctrl.HandleCommand(commitCmd, host) == "ok");
    assert(host.applyCalls == 1);
    assert(!host.lastApplyLocalSystem); // only 1 local display on win-host
    assert(host.lastBroadcastToPeer);
    assert(ctrl.CanUndo());

    const auto& after = ctrl.Placements();
    assert(ApproxEq(after[1].xMm, 0.0) && ApproxEq(after[1].yMm, 0.0));
    assert(ApproxEq(after[0].xMm, 599.3) && ApproxEq(after[0].yMm, 0.0));
    assert(ApproxEq(after[2].xMm, 939.5) && ApproxEq(after[2].yMm, 144.0));

    // Verify 0.000mm seam gaps and 0.00mm overlaps across all pairs.
    assert(ApproxEq(after[1].MaxX(), after[0].xMm));
    assert(ApproxEq(after[0].MaxX(), after[2].xMm));
    for (size_t i = 0u; i < after.size(); ++i)
    {
        for (size_t j = i + 1u; j < after.size(); ++j)
        {
            const double ox = PairOverlapX(after[i], after[j]);
            const double oy = PairOverlapY(after[i], after[j]);
            assert(!(ox > kArrangementOverlapEpsilonMm && oy > kArrangementOverlapEpsilonMm));
        }
    }

    auto dtoAfter = ctrl.SyncFromHost(ctrl.Placements(), true, true, false, false, true);
    assert(dtoAfter.undo);
    assert(dtoAfter.tiles[0].id == idPortrait);
    assert(dtoAfter.tiles[1].id == idLandscape);
    assert(dtoAfter.tiles[2].id == idLaptop);

    // Single undo rolls back ALL three displays to exact pre-commit fractional coordinates.
    assert(ctrl.HandleCommand(MakeSimpleCmd("layout.undo"), host) == "ok");
    assert(host.applyCalls == 2);
    assert(ctrl.Placements() == initial);
    assert(!ctrl.CanUndo());
    assert(ctrl.HandleCommand(MakeSimpleCmd("layout.undo"), host) == "layoutDenied");
}

void TestUnchangedTilePreservesExactFractionalCoords()
{
    ArrangementController ctrl;
    MockArrangementHost host;

    const std::vector<LayoutPlacementMm> initial = {
        LayoutPlacementMm{ "win:1", "win-host", "Left", 0u, 0.0, 0.0, 340.2, 599.3 },
        LayoutPlacementMm{ "win:2", "win-host", "Middle", 0u, 340.2, 0.0, 599.3, 340.2 },
        LayoutPlacementMm{ "mac:far", "mac-host", "Far", 1u, 1500.37, 220.84, 301.4, 196.2 },
    };

    auto dto = ctrl.SyncFromHost(initial, false, false, false, false, true);
    const uint32_t id1 = dto.tiles[0].id;
    const uint32_t id2 = dto.tiles[1].id;
    const uint32_t idFar = dto.tiles[2].id;

    // Swap two local displays; far tile sends rounded (1500, 221).
    assert(ctrl.HandleCommand(MakeCommitCmd({
        LayoutMoveEntry{ id2, 0, 0 },
        LayoutMoveEntry{ id1, 599, 0 },
        LayoutMoveEntry{ idFar, 1500, 221 },
    }), host) == "ok");

    assert(host.applyCalls == 1);
    assert(host.lastApplyLocalSystem); // 2 local displays swapped
    assert(host.lastBroadcastToPeer);
    assert(ApproxEq(ctrl.Placements()[1].xMm, 0.0));
    assert(ApproxEq(ctrl.Placements()[0].xMm, 599.3));
    assert(ApproxEq(ctrl.Placements()[2].xMm, 1500.37));
    assert(ApproxEq(ctrl.Placements()[2].yMm, 220.84));
}

void TestVerticalStackSwapAndNegativeCoords()
{
    ArrangementController ctrl;
    MockArrangementHost host;
    host.peerConnected = false; // Local-only works while peer is disconnected.

    const std::vector<LayoutPlacementMm> initial = {
        LayoutPlacementMm{ "win:top", "win-host", "Top", 0u, 0.0, 0.0, 600.4, 340.2 },
        LayoutPlacementMm{ "win:bottom", "win-host", "Bottom", 0u, 0.0, 340.2, 600.4, 196.7 },
    };

    auto dto = ctrl.SyncFromHost(initial, false, false, false, false, true);
    const uint32_t idTop = dto.tiles[0].id;
    const uint32_t idBottom = dto.tiles[1].id;

    // Swap top <-> bottom (bottom moves to (0, 0), top moves to rounded (0, 197)).
    assert(ctrl.HandleCommand(MakeCommitCmd({
        LayoutMoveEntry{ idBottom, 0, 0 },
        LayoutMoveEntry{ idTop, 0, 197 },
    }), host) == "ok");
    assert(host.applyCalls == 1);
    assert(host.lastApplyLocalSystem);
    assert(!host.lastBroadcastToPeer);
    assert(ApproxEq(ctrl.Placements()[1].yMm, 0.0));
    assert(ApproxEq(ctrl.Placements()[0].yMm, 196.7));
    assert(ApproxEq(ctrl.Placements()[1].MaxY(), ctrl.Placements()[0].yMm));

    // Also verify negative Y placement (-197) becomes the topological anchor
    // and the lower tile (top at 0) snaps seamlessly to eliminate the 0.3mm rounding overlap.
    assert(ctrl.HandleCommand(MakeCommitCmd({
        LayoutMoveEntry{ idBottom, 0, -197 },
        LayoutMoveEntry{ idTop, 0, 0 },
    }), host) == "ok");
    assert(ApproxEq(ctrl.Placements()[1].yMm, -197.0));
    assert(ApproxEq(ctrl.Placements()[0].yMm, -0.3));
    assert(ApproxEq(ctrl.Placements()[1].MaxY(), ctrl.Placements()[0].yMm));

    // Single undo rolls back only the most recent commit.
    assert(ctrl.HandleCommand(MakeSimpleCmd("layout.undo"), host) == "ok");
    assert(ApproxEq(ctrl.Placements()[1].yMm, 0.0));
    assert(ApproxEq(ctrl.Placements()[0].yMm, 196.7));
}

void TestRejectionsAndGuards()
{
    ArrangementController ctrl;
    MockArrangementHost host;

    const std::vector<LayoutPlacementMm> initial = {
        LayoutPlacementMm{ "win:A", "win-host", "A", 0u, 0.0, 0.0, 600.0, 340.0 },
        LayoutPlacementMm{ "mac:B", "mac-host", "B", 1u, 600.0, 0.0, 400.0, 200.0 },
    };

    auto dto = ctrl.SyncFromHost(initial, false, false, false, false, true);
    const uint32_t idA = dto.tiles[0].id;
    const uint32_t idB = dto.tiles[1].id;

    // 1. Overlapping invalid commit (> 12mm deep overlap) rejected without mutation.
    assert(ctrl.HandleCommand(MakeCommitCmd({
        LayoutMoveEntry{ idA, 0, 0 },
        LayoutMoveEntry{ idB, 550, 0 },
    }), host) == "layoutDenied");
    assert(host.applyCalls == 0);
    assert(ctrl.Placements() == initial);
    assert(!ctrl.CanUndo());

    // 2. Overlap epsilon boundary (snap disabled): 0.01mm allowed, 0.02mm rejected without mutation.
    {
        auto okEdge = initial;
        assert(TryCommitPlacementsWithSnap(
            okEdge,
            ctrl.TileIds(),
            { LayoutMoveEntry{ idA, 0, 0 }, LayoutMoveEntry{ idB, 600, 0 } },
            0.0));

        auto edgeBase = initial;
        edgeBase[1].xMm = 599.99;
        assert(TryCommitPlacementsWithSnap(
            edgeBase,
            ctrl.TileIds(),
            { LayoutMoveEntry{ idA, 0, 0 }, LayoutMoveEntry{ idB, 600, 0 } },
            0.0));
        assert(ApproxEq(edgeBase[1].xMm, 599.99));

        auto badEdge = initial;
        badEdge[1].xMm = 599.98;
        const auto badBefore = badEdge;
        assert(!TryCommitPlacementsWithSnap(
            badEdge,
            ctrl.TileIds(),
            { LayoutMoveEntry{ idA, 0, 0 }, LayoutMoveEntry{ idB, 600, 0 } },
            0.0));
        assert(badEdge == badBefore);
    }

    // 3. Empty, missing, extra, zero, stale, duplicate IDs rejected.
    assert(ctrl.HandleCommand(MakeCommitCmd({}), host) == "layoutDenied");
    assert(ctrl.HandleCommand(MakeCommitCmd({ LayoutMoveEntry{ idA, 0, 0 } }), host) == "layoutDenied");
    assert(ctrl.HandleCommand(MakeCommitCmd({
        LayoutMoveEntry{ idA, 0, 0 },
        LayoutMoveEntry{ idB, 600, 0 },
        LayoutMoveEntry{ 999u, 1000, 0 },
    }), host) == "layoutDenied");
    assert(ctrl.HandleCommand(MakeCommitCmd({
        LayoutMoveEntry{ 0u, 0, 0 },
        LayoutMoveEntry{ idB, 600, 0 },
    }), host) == "layoutDenied");
    assert(ctrl.HandleCommand(MakeCommitCmd({
        LayoutMoveEntry{ idA, 0, 0 },
        LayoutMoveEntry{ 99999u, 600, 0 },
    }), host) == "layoutDenied");
    assert(ctrl.HandleCommand(MakeCommitCmd({
        LayoutMoveEntry{ idA, 0, 0 },
        LayoutMoveEntry{ idA, 600, 0 },
    }), host) == "layoutDenied");

    // 4. Out-of-range coordinates (> 1,000,000) rejected.
    assert(ctrl.HandleCommand(MakeCommitCmd({
        LayoutMoveEntry{ idA, 0, 0 },
        LayoutMoveEntry{ idB, 1000001, 0 },
    }), host) == "layoutDenied");
    assert(ctrl.HandleCommand(MakeCommitCmd({
        LayoutMoveEntry{ idA, -1000001, 0 },
        LayoutMoveEntry{ idB, 600, 0 },
    }), host) == "layoutDenied");

    // 5. Calibration active rejected.
    host.calibrationActive = true;
    assert(ctrl.HandleCommand(MakeCommitCmd({
        LayoutMoveEntry{ idB, 0, 0 },
        LayoutMoveEntry{ idA, 400, 0 },
    }), host) == "layoutDenied");
    host.calibrationActive = false;

    // 6. Peer disconnected rejects cross-host layout commit.
    host.peerConnected = false;
    assert(ctrl.HandleCommand(MakeCommitCmd({
        LayoutMoveEntry{ idB, 0, 0 },
        LayoutMoveEntry{ idA, 400, 0 },
    }), host) == "layoutDenied");
    assert(host.applyCalls == 0);
    assert(ctrl.Placements() == initial);
    host.peerConnected = true;

    // 7. No-op commit returns "ok" without calling ApplyAndCommitLayout or creating undo.
    assert(ctrl.HandleCommand(MakeCommitCmd({
        LayoutMoveEntry{ idA, 0, 0 },
        LayoutMoveEntry{ idB, 600, 0 },
    }), host) == "ok");
    assert(host.applyCalls == 0);
    assert(!ctrl.CanUndo());

    // 8. Host apply failure preserves state and existing undo stack.
    assert(ctrl.HandleCommand(MakeCommitCmd({
        LayoutMoveEntry{ idB, 0, 0 },
        LayoutMoveEntry{ idA, 400, 0 },
    }), host) == "ok");
    assert(host.applyCalls == 1 && ctrl.CanUndo());
    const auto beforeFail = ctrl.Placements();
    host.applyResult = false;
    assert(ctrl.HandleCommand(MakeCommitCmd({
        LayoutMoveEntry{ idA, 0, 0 },
        LayoutMoveEntry{ idB, 600, 0 },
    }), host) == "layoutDenied");
    assert(ctrl.Placements() == beforeFail);
    assert(ctrl.CanUndo());
    host.applyResult = true;

    // 9. Helper guards: empty list, duplicate tileIds, >32 tiles, bad threshold/epsilon.
    {
        std::vector<LayoutPlacementMm> empty;
        assert(!TryCommitPlacementsWithSnap(empty, {}, {}));

        auto dupIds = initial;
        assert(!TryCommitPlacementsWithSnap(
            dupIds,
            { 7u, 7u },
            { LayoutMoveEntry{ 7u, 0, 0 }, LayoutMoveEntry{ 7u, 600, 0 } }));

        auto badParams = initial;
        assert(!TryCommitPlacementsWithSnap(
            badParams,
            ctrl.TileIds(),
            { LayoutMoveEntry{ idA, 0, 0 }, LayoutMoveEntry{ idB, 600, 0 } },
            -1.0));
        assert(!TryCommitPlacementsWithSnap(
            badParams,
            ctrl.TileIds(),
            { LayoutMoveEntry{ idA, 0, 0 }, LayoutMoveEntry{ idB, 600, 0 } },
            12.0,
            std::numeric_limits<double>::quiet_NaN()));

        std::vector<LayoutPlacementMm> tooMany(kMaxArrangementTiles + 1u);
        std::vector<uint32_t> tooManyIds(kMaxArrangementTiles + 1u);
        std::vector<LayoutMoveEntry> tooManyMoves(kMaxArrangementTiles + 1u);
        for (size_t i = 0u; i < tooMany.size(); ++i)
        {
            tooMany[i] = LayoutPlacementMm{ "id:" + std::to_string(i), "win-host", "D", 0u, static_cast<double>(i) * 100.0, 0.0, 50.0, 50.0 };
            tooManyIds[i] = static_cast<uint32_t>(i + 1u);
            tooManyMoves[i] = LayoutMoveEntry{ tooManyIds[i], static_cast<int32_t>(i) * 100, 0 };
        }
        assert(!TryCommitPlacementsWithSnap(tooMany, tooManyIds, tooManyMoves));
    }
}

void TestMax32TilesAndJsonRoundTripEndToEnd()
{
    ArrangementController ctrl;
    MockArrangementHost host;

    std::vector<LayoutPlacementMm> tiles;
    for (size_t i = 0u; i < kMaxArrangementTiles; ++i)
    {
        tiles.push_back(LayoutPlacementMm{
            "win:" + std::to_string(i),
            "win-host",
            "Display",
            0u,
            static_cast<double>(i) * 100.5,
            0.0,
            100.5,
            80.2,
        });
    }

    auto dto = ctrl.SyncFromHost(tiles, false, false, false, false, true);
    assert(dto.tiles.size() == kMaxArrangementTiles);

    // Reverse the order of all 32 tiles in one atomic JSON layout.commit command.
    CommandJson cmd = MakeCommitCmd({});
    for (size_t i = 0u; i < kMaxArrangementTiles; ++i)
    {
        const size_t slot = kMaxArrangementTiles - 1u - i;
        cmd.moves.push_back(LayoutMoveEntry{
            dto.tiles[i].id,
            static_cast<int32_t>(std::llround(static_cast<double>(slot) * 100.5)),
            0,
        });
    }
    auto json = BuildCommandJson(cmd);
    assert(json.has_value());
    assert(json->size() <= kMaxGpuiCommandJsonBytes);
    auto parsed = ParseCommandJson(*json);
    assert(parsed.has_value());

    assert(ctrl.HandleCommand(*parsed, host) == "ok");
    assert(host.applyCalls == 1);
    assert(host.lastApplyLocalSystem);
    assert(ApproxEq(ctrl.Placements()[kMaxArrangementTiles - 1u].xMm, 0.0));
    for (size_t slot = 1u; slot < kMaxArrangementTiles; ++slot)
    {
        const size_t prevIdx = kMaxArrangementTiles - slot;
        const size_t currIdx = kMaxArrangementTiles - 1u - slot;
        assert(ApproxEq(ctrl.Placements()[prevIdx].MaxX(), ctrl.Placements()[currIdx].xMm));
    }

    // One undo restores all 32 tiles to their exact original fractional positions.
    assert(ctrl.HandleCommand(MakeSimpleCmd("layout.undo"), host) == "ok");
    assert(ctrl.Placements() == tiles);
}

} // namespace

int main()
{
    TestHeterogeneousSubMmSwapAndSingleStepUndo();
    TestUnchangedTilePreservesExactFractionalCoords();
    TestVerticalStackSwapAndNegativeCoords();
    TestRejectionsAndGuards();
    TestMax32TilesAndJsonRoundTripEndToEnd();
    std::printf("test_wave6_arrangement_commit: all 5 suites passed\n");
    return 0;
}
