// DisplayConstantsConvergenceTests — 显示器物理常量收敛：协议 / 引擎 / 对账 回归（纯 C++20，macOS 可直接运行）。
//
// 覆盖：
//   1. 0x11 线格式：UnifiedDisplayOriginMm.rotationDegrees / UnifiedWorkspaceLayout.canonicalOrigins 往返与向后兼容
//   2. RecordAuthoritativeDisplayConstants（共享槽位、永不抹除兄弟）vs RecordInitialDisplayConstantsIfMissing（运行期只读）
//   3. MergeCanonicalDisplayOrigins 逐 key LWW + 同时间戳回填
//   4. 三屏全排列 / 瞬时错误旋转 / 跨 OS EDID 差异：规范槽位 0 漂移、不被踢出、投影 100% 一致
//   5. 结构性活跃集写入闸门 + 跨主机夹心保轴稳态更新
//   6. 0 屏占位 → 单屏切回 → HPD 幽灵复活的电平触发对账闭环 + 退避器 + 反无头
//   7. OS 投影就绪判定

#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../DisplayConvergence.h"
#include "../PeerLayout.h"
#include "../PeerProtocol.h"
#include "../PhysicalTopology.h"
#include "../SystemDisplay.h"

namespace
{
    int g_failures = 0;
    int g_checks = 0;

#define CHECK(cond)                                                                                  \
    do                                                                                               \
    {                                                                                                \
        ++g_checks;                                                                                  \
        if (!(cond))                                                                                 \
        {                                                                                            \
            ++g_failures;                                                                            \
            std::fprintf(stderr, "  CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
        }                                                                                            \
    } while (0)

    bool Near(double a, double b, double tol = 0.05)
    {
        return std::fabs(a - b) <= tol;
    }

    using PeerProtocol::MakeRememberedDisplayOriginKey;
    using PeerProtocol::UnifiedDisplayOriginMm;
    using OriginMap = std::unordered_map<std::string, UnifiedDisplayOriginMm>;

    std::string const kWin = "win-host";
    std::string const kMac = "mac-host";

    PeerProtocol::PeerDisplayDescriptor MakeDesc(
        std::string key, double bx, double by, double bw, double bh, double mmW, double mmH,
        int rot, bool primary, bool builtin = false, bool active = true)
    {
        PeerProtocol::PeerDisplayDescriptor d{};
        d.displayKey = key;
        d.name = key;
        d.pnpId = builtin ? "APPA04E" : "RTK2A33";
        d.serialNumber = builtin ? 1u : (key.find("4354") != std::string::npos ? 4354u : 4352u);
        d.boundsX = bx;
        d.boundsY = by;
        d.boundsW = bw;
        d.boundsH = bh;
        d.pixelWidth = static_cast<int>(bw);
        d.pixelHeight = static_cast<int>(bh);
        d.scaleFactor = 1.0;
        d.rotationDegrees = rot;
        d.orientedWidthMm = mmW;
        d.orientedHeightMm = mmH;
        d.isActive = active;
        d.isPrimary = primary;
        d.isBuiltin = builtin;
        return d;
    }

    PeerProtocol::UnifiedDisplayPlacement const* FindDisp(
        PeerProtocol::UnifiedWorkspaceLayout const& l, std::string const& host, std::string const& key)
    {
        for (auto const& d : l.displays)
            if (d.hostId == host && d.displayKey == key) return &d;
        return nullptr;
    }

    PeerProtocol::PhysicalPortEntry Port(std::string id, std::string host, std::string ep, bool confirmed = true)
    {
        PeerProtocol::PhysicalPortEntry p{};
        p.portId = std::move(id);
        p.kind = "dp";
        p.label = "DP";
        p.hostId = host;
        p.endpointKey = std::move(ep);
        p.confirmed = confirmed;
        p.detected = true;
        return p;
    }

    // 两块共享 RedMi：竖屏 (win UID4354 / mac MAC4354) 与横屏 (win UID4352 / mac MAC4352)；MacBook 内屏仅 mac。
    PeerProtocol::PhysicalTopologyConfig MakeTopology(std::string const& portOwner, std::string const& landOwner,
                                                      uint64_t revision = 5)
    {
        PeerProtocol::PhysicalTopologyConfig cfg{};
        cfg.revision = revision;
        cfg.updatedAtMs = 1000;
        cfg.originHostId = kWin;
        PeerProtocol::PhysicalMergedGroup port{};
        port.groupId = "g-port";
        port.endpointKeys = { kWin + "|UID4354", kMac + "|MAC4354" };
        port.ports = { Port("p-win-port", kWin, kWin + "|UID4354"), Port("p-mac-port", kMac, kMac + "|MAC4354") };
        port.activePortId = portOwner == kWin ? "p-win-port" : "p-mac-port";
        PeerProtocol::PhysicalMergedGroup land{};
        land.groupId = "g-land";
        land.endpointKeys = { kWin + "|UID4352", kMac + "|MAC4352" };
        land.ports = { Port("p-win-land", kWin, kWin + "|UID4352"), Port("p-mac-land", kMac, kMac + "|MAC4352") };
        land.activePortId = landOwner == kWin ? "p-win-land" : "p-mac-land";
        cfg.mergedGroups = { port, land };
        return cfg;
    }

    // 规范常量（已含两端 EDID 尺寸差异，中心一致）：Portrait(-293) - Landscape(43) - MacBook(642)
    OriginMap MakeCanonicalOrigins()
    {
        OriginMap o;
        o[MakeRememberedDisplayOriginKey(kWin, "UID4354")] = { -293.0, -130.0, 1000, 336.0, 597.0, 90 };
        o[MakeRememberedDisplayOriginKey(kMac, "MAC4354")] = { -293.5, -131.2, 1000, 337.0, 599.3, 90 };
        o[MakeRememberedDisplayOriginKey(kWin, "UID4352")] = { 43.0, 0.0, 1000, 597.0, 336.0, 0 };
        o[MakeRememberedDisplayOriginKey(kMac, "MAC4352")] = { 41.9, -0.5, 1000, 599.3, 337.0, 0 };
        o[MakeRememberedDisplayOriginKey(kMac, "mac-builtin")] = { 642.0, 100.0, 1000, 301.2, 195.6, 0 };
        return o;
    }

    // ---------------------------------------------------------------------------------------------
    // 1. Wire JSON
    // ---------------------------------------------------------------------------------------------
    void TestWireRotationAndCanonicalOrigins()
    {
        std::puts("[1] wire: rotationDegrees / canonicalOrigins round-trip + legacy compat");
        CHECK(PeerProtocol::NormalizeRotationDegrees(0) == 0);
        CHECK(PeerProtocol::NormalizeRotationDegrees(90) == 90);
        CHECK(PeerProtocol::NormalizeRotationDegrees(-90) == 270);
        CHECK(PeerProtocol::NormalizeRotationDegrees(450) == 90);
        CHECK(PeerProtocol::NormalizeRotationDegrees(44) == 0);
        CHECK(PeerProtocol::NormalizeRotationDegrees(46) == 90);
        CHECK(PeerProtocol::NormalizeRotationDegrees(359) == 0);
        CHECK(PeerProtocol::NormalizeOptionalRotationDegrees(-1) == -1);
        CHECK(PeerProtocol::NormalizeOptionalRotationDegrees(270) == 270);

        // UnifiedDisplayOriginMm 保持 5 字段聚合初始化兼容，rotationDegrees 缺省 -1
        UnifiedDisplayOriginMm legacy{ 1.0, 2.0, 3, 4.0, 5.0 };
        CHECK(legacy.rotationDegrees == -1);

        // PeerLinkConfig.rememberedDisplayOrigins 序列化：rotation 仅在 >= 0 时出现
        PeerProtocol::PeerLinkConfig cfg{};
        cfg.localHostId = kWin;
        cfg.rememberedDisplayOrigins["a#x"] = { 1.0, 2.0, 10, 336.0, 597.0, 270 };
        cfg.rememberedDisplayOrigins["a#y"] = { 3.0, 4.0, 11, 597.0, 336.0, -1 };
        std::string const json = PeerProtocol::SerializePeerLinkConfig(cfg);
        auto parsed = PeerProtocol::ParsePeerLinkConfig(json);
        CHECK(parsed.has_value());
        if (parsed)
        {
            CHECK(parsed->rememberedDisplayOrigins.at("a#x").rotationDegrees == 270);
            CHECK(parsed->rememberedDisplayOrigins.at("a#y").rotationDegrees == -1);
            CHECK(parsed->rememberedDisplayOrigins.at("a#x") == cfg.rememberedDisplayOrigins.at("a#x"));
        }
        CHECK(json.find("\"rotationDegrees\":270") != std::string::npos);
        // 恰好只有一个 rotationDegrees（a#y 未设置不得输出；unifiedLayout 里没有显示器）
        CHECK(json.find("\"rotationDegrees\"") == json.rfind("\"rotationDegrees\""));

        // 旧版（无 rotationDegrees）JSON 解析为 -1；越界/负值不当作有效旋转
        auto legacyParsed = PeerProtocol::ParsePeerLinkConfig(
            R"({"v":2,"localHostId":"w","rememberedDisplayOrigins":{"k#1":{"xMm":1,"yMm":2,"widthMm":3,"heightMm":4},"k#2":{"xMm":1,"yMm":2,"rotationDegrees":450},"k#3":{"xMm":1,"yMm":2,"rotationDegrees":-5}}})");
        CHECK(legacyParsed.has_value());
        if (legacyParsed)
        {
            CHECK(legacyParsed->rememberedDisplayOrigins.at("k#1").rotationDegrees == -1);
            CHECK(legacyParsed->rememberedDisplayOrigins.at("k#2").rotationDegrees == 90);
            CHECK(legacyParsed->rememberedDisplayOrigins.at("k#3").rotationDegrees == -1);
        }

        // UnifiedWorkspaceLayout (0x11) canonicalOrigins
        PeerProtocol::UnifiedWorkspaceLayout layout{};
        layout.updatedAtMs = 777;
        layout.updatedByHostId = kWin;
        PeerProtocol::UnifiedDisplayPlacement d{};
        d.hostId = kWin;
        d.displayKey = "UID4354";
        layout.displays.push_back(d);
        std::string const bare = PeerProtocol::SerializeUnifiedWorkspaceLayout(layout);
        CHECK(bare.find("canonicalOrigins") == std::string::npos);
        auto bareParsed = PeerProtocol::ParseUnifiedWorkspaceLayout(bare);
        CHECK(bareParsed.has_value() && !bareParsed->canonicalOrigins.has_value());

        layout.canonicalOrigins = OriginMap{};
        CHECK(PeerProtocol::SerializeUnifiedWorkspaceLayout(layout).find("canonicalOrigins") == std::string::npos);

        layout.canonicalOrigins = MakeCanonicalOrigins();
        std::string const withCo = PeerProtocol::SerializeUnifiedWorkspaceLayout(layout);
        CHECK(withCo.find("\"canonicalOrigins\"") != std::string::npos);
        CHECK(withCo.find("\"win-host#UID4354\"") != std::string::npos);
        auto coParsed = PeerProtocol::ParseUnifiedWorkspaceLayout(withCo);
        CHECK(coParsed.has_value() && coParsed->canonicalOrigins.has_value());
        if (coParsed && coParsed->canonicalOrigins)
        {
            CHECK(*coParsed->canonicalOrigins == MakeCanonicalOrigins());
            CHECK(coParsed->canonicalOrigins->at("win-host#UID4354").rotationDegrees == 90);
        }
        CHECK(*coParsed == layout);
        // 空对象 / 非对象 → nullopt
        auto emptyCo = PeerProtocol::ParseUnifiedWorkspaceLayout(R"({"displays":[],"canonicalOrigins":{}})");
        CHECK(emptyCo.has_value() && !emptyCo->canonicalOrigins.has_value());
    }

    // ---------------------------------------------------------------------------------------------
    // 2. Authoritative vs Initial-if-missing
    // ---------------------------------------------------------------------------------------------
    PeerProtocol::UnifiedDisplayPlacement Placement(
        std::string host, std::string key, double x, double y, double w, double h, int rot = 0)
    {
        PeerProtocol::UnifiedDisplayPlacement p{};
        p.hostId = std::move(host);
        p.displayKey = std::move(key);
        p.xMm = x;
        p.yMm = y;
        p.widthMm = w;
        p.heightMm = h;
        p.rotationDegrees = rot;
        return p;
    }

    void TestAuthoritativeVsInitialIsolation()
    {
        std::puts("[2] RecordAuthoritative (shared slot, never erase) vs RecordInitialIfMissing (read-only)");
        auto topo = MakeTopology(kWin, kWin);
        std::string const winPort = MakeRememberedDisplayOriginKey(kWin, "UID4354");
        std::string const macPort = MakeRememberedDisplayOriginKey(kMac, "MAC4354");

        OriginMap origins;
        origins[winPort] = { -293.0, -130.0, 100, 336.0, 597.0, 90 };
        origins[macPort] = { -294.0, -131.0, 100, 338.0, 599.0, 270 };

        PeerProtocol::UnifiedWorkspaceLayout layout{};
        layout.updatedAtMs = 200;
        layout.displays = { Placement(kWin, "UID4354", -250.0, -100.0, 336.0, 597.0, 90) };

        // —— 运行期只读路径：已存在 key 一律不覆盖 ——
        OriginMap const before = origins;
        PeerProtocol::RecordInitialDisplayConstantsIfMissing(origins, layout, &topo);
        CHECK(origins == before);

        // 运行期新 key：合并组兄弟已存在 → 以兄弟规范槽位中心对齐播种
        layout.displays = { Placement(kWin, "UID4354", -250.0, -100.0, 336.0, 597.0, 90) };
        OriginMap onlyMac;
        onlyMac[macPort] = { -294.0, -131.0, 100, 338.0, 599.0, 270 };
        PeerProtocol::RecordInitialDisplayConstantsIfMissing(onlyMac, layout, &topo);
        CHECK(onlyMac.size() == 2u);
        CHECK(Near(onlyMac.at(winPort).xMm, -294.0 + (338.0 - 336.0) * 0.5)); // -293
        CHECK(Near(onlyMac.at(winPort).yMm, -131.0 + (599.0 - 597.0) * 0.5)); // -130
        CHECK(onlyMac.at(winPort).rotationDegrees == 90);
        CHECK(onlyMac.at(macPort).xMm == -294.0 && onlyMac.at(macPort).rotationDegrees == 270);

        // 运行期新 key：无兄弟 → 按自身初始摆放播种
        OriginMap fresh;
        PeerProtocol::RecordInitialDisplayConstantsIfMissing(fresh, layout, nullptr);
        CHECK(fresh.size() == 1u && Near(fresh.at(winPort).xMm, -250.0) && fresh.at(winPort).rotationDegrees == 90);

        // —— 权威路径：覆盖自身槽位，兄弟共享槽位中心对齐跟随，保留兄弟自己的尺寸 / 旋转，永不抹除 ——
        PeerProtocol::RecordAuthoritativeDisplayConstants(origins, layout, &topo, 300);
        CHECK(origins.at(winPort).xMm == -250.0 && origins.at(winPort).yMm == -100.0);
        CHECK(origins.at(winPort).updatedAtMs == 300);
        CHECK(origins.count(macPort) == 1u);
        CHECK(Near(origins.at(macPort).xMm, -251.0)); // -250 + (336-338)/2
        CHECK(Near(origins.at(macPort).yMm, -101.0)); // -100 + (597-599)/2
        CHECK(origins.at(macPort).widthMm == 338.0 && origins.at(macPort).heightMm == 599.0);
        CHECK(origins.at(macPort).rotationDegrees == 90); // 严格托管：兄弟旋转强制同步为权威屏旋转
        CHECK(origins.at(macPort).updatedAtMs == 300);

        // 旧 API 兼容包装：同样永不抹除兄弟（旧实现会 erase）
        OriginMap legacyOrigins = before;
        layout.displays[0].xMm = -100.0; // 位移 > 15mm
        PeerProtocol::RecordRememberedDisplayOrigins(legacyOrigins, layout, &topo);
        CHECK(legacyOrigins.count(macPort) == 1u);
        CHECK(Near(legacyOrigins.at(macPort).xMm, -101.0));

        // 兄弟缺尺寸（旧数据）→ 以活跃屏坐标播种并继承活跃屏旋转
        OriginMap noSize;
        noSize[macPort] = { 999.0, 999.0, 50, 0.0, 0.0, 270 };
        PeerProtocol::RecordAuthoritativeDisplayConstants(noSize, layout, &topo, 300);
        CHECK(Near(noSize.at(macPort).xMm, -100.0) && noSize.at(macPort).rotationDegrees == 90);

        // layout.canonicalOrigins 被 LWW 合并（权威 & 运行期都合并）
        PeerProtocol::UnifiedWorkspaceLayout withCo{};
        withCo.updatedAtMs = 400;
        withCo.canonicalOrigins = OriginMap{};
        (*withCo.canonicalOrigins)["x#1"] = { 5.0, 6.0, 450, 100.0, 200.0, 180 };
        OriginMap target;
        PeerProtocol::RecordInitialDisplayConstantsIfMissing(target, withCo, nullptr);
        CHECK(target.count("x#1") == 1u && target.at("x#1").rotationDegrees == 180);
        OriginMap target2;
        PeerProtocol::RecordAuthoritativeDisplayConstants(target2, withCo, nullptr, 0);
        CHECK(target2.count("x#1") == 1u);

        // LRU 封顶：保护活跃键及其合并组兄弟键，其余按 updatedAtMs 新→旧
        OriginMap big;
        for (int i = 0; i < 40; ++i)
        {
            big["old#d" + std::to_string(i)] = { static_cast<double>(i), 0.0, 2000 + i, 0.0, 0.0, -1 };
        }
        big[macPort] = { 1.0, 1.0, 1, 338.0, 599.0, 270 }; // 极旧，但是活跃屏的合并组兄弟 → 受保护
        layout.displays = { Placement(kWin, "UID4354", -250.0, -100.0, 336.0, 597.0, 90) };
        PeerProtocol::RecordAuthoritativeDisplayConstants(big, layout, &topo, 3000);
        CHECK(big.size() == PeerProtocol::kMaxRememberedDisplayOrigins);
        CHECK(big.count(winPort) == 1u && big.count(macPort) == 1u);
        CHECK(big.count("old#d0") == 0u && big.count("old#d39") == 1u);
    }

    // ---------------------------------------------------------------------------------------------
    // 3. Merge LWW
    // ---------------------------------------------------------------------------------------------
    void TestMergeCanonicalLww()
    {
        std::puts("[3] MergeCanonicalDisplayOrigins per-entry LWW + equal-stamp backfill");
        OriginMap local;
        local["a#1"] = { 10.0, 20.0, 100, 0.0, 0.0, -1 };
        local["a#2"] = { 30.0, 40.0, 100, 336.0, 597.0, 90 };
        OriginMap incoming;
        incoming["a#1"] = { 99.0, 99.0, 100, 336.0, 597.0, 270 }; // 同时间戳：只回填
        incoming["a#2"] = { 55.0, 66.0, 90, 1.0, 1.0, 0 };        // 更旧：忽略
        incoming["a#3"] = { 7.0, 8.0, 5, 0.0, 0.0, -1 };          // 缺失：接受
        CHECK(PeerProtocol::MergeCanonicalDisplayOrigins(local, incoming));
        CHECK(local.at("a#1").xMm == 10.0 && local.at("a#1").yMm == 20.0);
        CHECK(local.at("a#1").rotationDegrees == 270 && local.at("a#1").widthMm == 336.0);
        CHECK(local.at("a#2").xMm == 30.0 && local.at("a#2").rotationDegrees == 90);
        CHECK(local.count("a#3") == 1u);

        OriginMap newer;
        newer["a#2"] = { 55.0, 66.0, 200, 0.0, 0.0, -1 }; // 更新但未带尺寸/旋转 → 沿用本地可选字段
        CHECK(PeerProtocol::MergeCanonicalDisplayOrigins(local, newer));
        CHECK(local.at("a#2").xMm == 55.0 && local.at("a#2").yMm == 66.0 && local.at("a#2").updatedAtMs == 200);
        CHECK(local.at("a#2").rotationDegrees == 90 && local.at("a#2").widthMm == 336.0);
        CHECK(!PeerProtocol::MergeCanonicalDisplayOrigins(local, newer)); // 幂等

        // P2-9: MergeCanonicalDisplayOrigins 超过 kMaxRememberedDisplayOrigins (32) 时按保护键 + 最新时间戳封顶淘汰
        {
            auto topo = MakeTopology(kWin, kWin);
            std::string const winPort = MakeRememberedDisplayOriginKey(kWin, "UID4354");
            std::string const macPort = MakeRememberedDisplayOriginKey(kMac, "MAC4354");
            OriginMap capped;
            capped[winPort] = { -293.0, -130.0, 1, 336.0, 597.0, 90 }; // 极旧但属于物理拓扑合并组 → 受保护
            capped[macPort] = { -293.5, -131.2, 2, 337.0, 599.3, 90 };
            OriginMap incomingMany;
            for (int i = 0; i < 40; ++i)
            {
                incomingMany["peer#disp" + std::to_string(i)] = {
                    static_cast<double>(i), 0.0, 1000 + i, 500.0, 300.0, 0
                };
            }
            CHECK(PeerProtocol::MergeCanonicalDisplayOrigins(capped, incomingMany, &topo));
            CHECK(capped.size() == PeerProtocol::kMaxRememberedDisplayOrigins);
            CHECK(capped.count(winPort) == 1u && capped.count(macPort) == 1u);
            CHECK(capped.count("peer#disp39") == 1u);
            CHECK(capped.count("peer#disp0") == 0u);
        }

        // P1-6: StripRemotePeerDisplaysOnUnpair 仅剥离远端，不以 nowMs 改写本机既有规范常量时间戳
        {
            OriginMap unpairOrigins;
            unpairOrigins[MakeRememberedDisplayOriginKey(kWin, "UID4354")] = { -293.0, -130.0, 1000, 336.0, 597.0, 90 };
            unpairOrigins[MakeRememberedDisplayOriginKey(kMac, "MAC4354")] = { -293.5, -131.2, 1000, 337.0, 599.3, 90 };
            PeerProtocol::UnifiedWorkspaceLayout existing{};
            existing.updatedAtMs = 1000;
            existing.displays = {
                Placement(kWin, "UID4354", -293.0, -130.0, 336.0, 597.0, 90),
                Placement(kMac, "MAC4354", -293.5, -131.2, 337.0, 599.3, 90),
            };
            auto stripped = PeerLayout::StripRemotePeerDisplaysOnUnpair(existing, kWin, unpairOrigins, 99999);
            CHECK(stripped.has_value() && stripped->displays.size() == 1u);
            CHECK(unpairOrigins.size() == 1u);
            CHECK(unpairOrigins.at(MakeRememberedDisplayOriginKey(kWin, "UID4354")).updatedAtMs == 1000);
        }
    }

    // ---------------------------------------------------------------------------------------------
    // 4. 三屏全排列零漂移
    // ---------------------------------------------------------------------------------------------
    struct Combo
    {
        std::string portOwner;
        std::string landOwner;
        bool transientPortRotation; // Windows 唤醒后瞬时上报 597×336 @0°
        int portRotation;           // 90 / 270
        bool macCrossEdid;          // mac 端上报 599.3×337 (EDID 差异)；否则按 win 同尺寸
    };

    struct StepResult
    {
        PeerProtocol::UnifiedWorkspaceLayout layout;
        std::vector<PeerLayout::ProjectedOsOrigin> winProjection;
    };

    void TestThreeScreenPermutationZeroDrift()
    {
        std::puts("[4] 3-screen permutations: zero drift, never kicked, identical OS projection");
        OriginMap origins = MakeCanonicalOrigins();
        OriginMap const initialOrigins = origins;

        // 规范中心（统一毫米系）
        struct Center
        {
            double x, y;
        };
        Center const portC{ -293.0 + 336.0 * 0.5, -130.0 + 597.0 * 0.5 };
        Center const landC{ 43.0 + 597.0 * 0.5, 0.0 + 336.0 * 0.5 };
        Center const builtC{ 642.0 + 301.2 * 0.5, 100.0 + 195.6 * 0.5 };
        constexpr double kCenterTol = 0.7; // 跨 OS EDID (597 vs 599.3) 的半差上限 ≈ 1.15 → 相对各自规范记录 <= 0.7

        std::vector<Combo> const seq = {
            { kWin, kWin, false, 90, false },  // 1 初始
            { kMac, kWin, false, 90, true },   // 2 竖屏切 Mac
            { kMac, kMac, false, 90, true },   // 3 双屏全切 Mac（Windows 0 活跃）
            { kWin, kMac, false, 90, true },   // 4 竖屏回 Windows
            { kWin, kWin, true, 90, false },   // 5 横屏回 Windows + 竖屏瞬时错误旋转
            { kWin, kMac, false, 270, true },  // 6 横屏切 Mac，竖屏 270°
            { kMac, kMac, false, 90, true },   // 7
            { kMac, kWin, false, 90, true },   // 8
            { kWin, kWin, true, 270, false },  // 9 瞬时错误旋转 + 270°
            { kMac, kWin, false, 90, true },   // 10
            { kWin, kMac, false, 90, true },   // 11
            { kWin, kWin, false, 90, false },  // 12 回到与 1 相同组合
            { kMac, kMac, false, 90, true },   // 13
            { kWin, kWin, true, 90, false },   // 14 瞬时错误旋转收尾
        };

        // 持久化的初始 unifiedLayout（用户校准过的规范摆放）
        std::optional<PeerProtocol::UnifiedWorkspaceLayout> prev;
        {
            PeerProtocol::UnifiedWorkspaceLayout seed{};
            seed.updatedAtMs = 1000;
            seed.updatedByHostId = kWin;
            seed.displays = {
                Placement(kWin, "UID4354", -293.0, -130.0, 336.0, 597.0, 90),
                Placement(kWin, "UID4352", 43.0, 0.0, 597.0, 336.0, 0),
                Placement(kMac, "mac-builtin", 642.0, 100.0, 301.2, 195.6, 0),
            };
            seed.displays[0].isPrimary = true;
            prev = seed;
        }
        std::unordered_map<std::string, std::vector<PeerLayout::ProjectedOsOrigin>> projectionByCombo;
        int64_t now = 2000;

        for (size_t step = 0; step < seq.size(); ++step)
        {
            auto const& c = seq[step];
            auto topo = MakeTopology(c.portOwner, c.landOwner, 5);

            PeerProtocol::PeerHostTopology win{};
            win.hostId = kWin;
            win.hostName = "PC";
            win.os = "windows";
            PeerProtocol::PeerHostTopology mac{};
            mac.hostId = kMac;
            mac.hostName = "Mac";
            mac.os = "macos";
            mac.displays.push_back(MakeDesc("mac-builtin", 0, 0, 1512, 982, 301.2, 195.6, 0, true, true));

            std::vector<PeerLayout::OsDisplayTarget> winTargets;
            // Windows OS 坐标刻意乱序：横屏在左、竖屏在右（规范槽位才是唯一真相）
            if (c.portOwner == kWin)
            {
                auto d = c.transientPortRotation
                    ? MakeDesc("UID4354", 3840, 0, 3840, 2160, 597.0, 336.0, 0, false)
                    : MakeDesc("UID4354", 3840, 0, 2160, 3840, 336.0, 597.0, c.portRotation, false);
                win.displays.push_back(d);
                winTargets.push_back({ "UID4354", "RTK2A33", 4354u,
                                       static_cast<int>(d.boundsW), static_cast<int>(d.boundsH), false });
            }
            else
            {
                double const w = c.macCrossEdid ? 337.0 : 336.0;
                double const h = c.macCrossEdid ? 599.3 : 597.0;
                mac.displays.push_back(MakeDesc("MAC4354", -1440, -300, 1440, 2560, w, h, c.portRotation, false));
            }
            if (c.landOwner == kWin)
            {
                auto d = MakeDesc("UID4352", 0, 0, 3840, 2160, 597.0, 336.0, 0, win.displays.empty());
                win.displays.push_back(d);
                winTargets.push_back({ "UID4352", "RTK2A33", 4352u, 3840, 2160, win.displays.size() == 1u });
            }
            else
            {
                double const w = c.macCrossEdid ? 599.3 : 597.0;
                double const h = c.macCrossEdid ? 337.0 : 336.0;
                mac.displays.push_back(MakeDesc("MAC4352", 1512, 0, 1920, 1080, w, h, 0, false));
            }
            win.activeDisplayCount = static_cast<int>(win.displays.size());
            mac.activeDisplayCount = static_cast<int>(mac.displays.size());
            if (!win.displays.empty() && !winTargets.empty())
            {
                // 保证有主屏
                bool anyPrimary = false;
                for (auto const& t : winTargets) anyPrimary = anyPrimary || t.isPrimary;
                if (!anyPrimary) winTargets.front().isPrimary = true;
                bool anyDescPrimary = false;
                for (auto const& d : win.displays) anyDescPrimary = anyDescPrimary || d.isPrimary;
                if (!anyDescPrimary) win.displays.front().isPrimary = true;
            }

            now += 10;
            auto layout = PeerLayout::SynthesizeOrMergeUnifiedLayout(
                prev, win, mac, now, false, &origins, &topo);
            // 运行期只读：绝不改写既有常量
            PeerProtocol::RecordInitialDisplayConstantsIfMissing(origins, layout, &topo);

            auto check = [&](std::string const& host, std::string const& key, Center const& cc) {
                auto const* p = FindDisp(layout, host, key);
                if (!p) std::fprintf(stderr, "    step %zu missing %s#%s\n", step + 1, host.c_str(), key.c_str());
                CHECK(p != nullptr);
                if (!p) return;
                double const cx = p->xMm + p->widthMm * 0.5;
                double const cy = p->yMm + p->heightMm * 0.5;
                bool const ok = Near(cx, cc.x, kCenterTol) && Near(cy, cc.y, kCenterTol);
                if (!ok)
                {
                    std::fprintf(stderr, "    step %zu %s#%s center (%.2f, %.2f) expected (%.2f, %.2f)\n",
                                 step + 1, host.c_str(), key.c_str(), cx, cy, cc.x, cc.y);
                }
                CHECK(ok);
                // 绝不被踢到 MacBook 上方 / 画布外
                CHECK(p->yMm > -200.0 && p->yMm < 300.0);
            };
            check(kMac, "mac-builtin", builtC);
            check(c.portOwner, c.portOwner == kWin ? "UID4354" : "MAC4354", portC);
            check(c.landOwner, c.landOwner == kWin ? "UID4352" : "MAC4352", landC);

            // 镜像视角：Mac 作为本地 / Windows 作为对端，规范槽位同样 0 漂移
            {
                auto mirrored = PeerLayout::SynthesizeOrMergeUnifiedLayout(
                    prev, mac, win, now, false, &origins, &topo);
                for (auto const& d : mirrored.displays)
                {
                    Center const* cc = nullptr;
                    if (d.displayKey == "mac-builtin") cc = &builtC;
                    else if (d.displayKey == "UID4354" || d.displayKey == "MAC4354") cc = &portC;
                    else if (d.displayKey == "UID4352" || d.displayKey == "MAC4352") cc = &landC;
                    if (!cc) continue;
                    double const cx = d.xMm + d.widthMm * 0.5;
                    double const cy = d.yMm + d.heightMm * 0.5;
                    bool const ok = Near(cx, cc->x, kCenterTol) && Near(cy, cc->y, kCenterTol);
                    if (!ok)
                    {
                        std::fprintf(stderr, "    mirror step %zu %s center (%.2f, %.2f) expected (%.2f, %.2f)\n",
                                     step + 1, d.displayKey.c_str(), cx, cy, cc->x, cc->y);
                    }
                    CHECK(ok);
                }
            }

            // 投影：相同（非瞬时）主机组合 → 100% 相同 OS 原点
            if (!winTargets.empty())
            {
                auto proj = PeerLayout::ProjectHostDisplaysToOsOrigins(layout, kWin, winTargets);
                std::string const comboKey = c.portOwner + "/" + c.landOwner + (c.transientPortRotation ? "/T" : "");
                if (!c.transientPortRotation)
                {
                    auto it = projectionByCombo.find(comboKey);
                    if (it == projectionByCombo.end()) projectionByCombo[comboKey] = proj;
                    else CHECK(it->second == proj);
                }
            }
            prev = std::move(layout);
        }

        // 14 次切换后规范常量 0 漂移 / 0 丢失 / 旋转保持
        CHECK(origins == initialOrigins);
        CHECK(origins.at(MakeRememberedDisplayOriginKey(kWin, "UID4354")).rotationDegrees == 90);
        CHECK(origins.at(MakeRememberedDisplayOriginKey(kMac, "MAC4354")).rotationDegrees == 90);
        CHECK(origins.at(MakeRememberedDisplayOriginKey(kWin, "UID4352")).rotationDegrees == 0);
        CHECK(origins.size() == 5u);
    }

    // 单独覆盖：存活屏瞬时朝向翻转后再恢复，中心保持（无累积漂移）
    void TestTransientRotationRoundTripNoAccumulatedDrift()
    {
        std::puts("[4b] transient rotation flip + restore keeps canonical center");
        auto topo = MakeTopology(kWin, kWin);
        OriginMap origins = MakeCanonicalOrigins();

        PeerProtocol::PeerHostTopology mac{};
        mac.hostId = kMac;
        mac.os = "macos";
        mac.displays.push_back(MakeDesc("mac-builtin", 0, 0, 1512, 982, 301.2, 195.6, 0, true, true));
        mac.activeDisplayCount = 1;

        auto makeWin = [&](bool transient) {
            PeerProtocol::PeerHostTopology win{};
            win.hostId = kWin;
            win.os = "windows";
            win.displays.push_back(transient
                ? MakeDesc("UID4354", 0, 0, 3840, 2160, 597.0, 336.0, 0, true)
                : MakeDesc("UID4354", 0, 0, 2160, 3840, 336.0, 597.0, 90, true));
            win.displays.push_back(MakeDesc("UID4352", 2160, 0, 3840, 2160, 597.0, 336.0, 0, false));
            win.activeDisplayCount = 2;
            return win;
        };

        auto layout = PeerLayout::SynthesizeOrMergeUnifiedLayout(std::nullopt, makeWin(false), mac, 100, false, &origins, &topo);
        auto const* p0 = FindDisp(layout, kWin, "UID4354");
        CHECK(p0 && Near(p0->xMm, -293.0) && Near(p0->yMm, -130.0));
        for (int i = 0; i < 6; ++i)
        {
            layout = PeerLayout::SynthesizeOrMergeUnifiedLayout(layout, makeWin(true), mac, 200 + i, false, &origins, &topo);
            auto const* t = FindDisp(layout, kWin, "UID4354");
            CHECK(t && Near(t->xMm + t->widthMm * 0.5, -125.0, 0.01) && Near(t->yMm + t->heightMm * 0.5, 168.5, 0.01));
            layout = PeerLayout::SynthesizeOrMergeUnifiedLayout(layout, makeWin(false), mac, 300 + i, false, &origins, &topo);
            auto const* r = FindDisp(layout, kWin, "UID4354");
            CHECK(r && Near(r->xMm, -293.0, 0.01) && Near(r->yMm, -130.0, 0.01));
        }
    }

    // ---------------------------------------------------------------------------------------------
    // 5. Write gate + sandwich
    // ---------------------------------------------------------------------------------------------
    void TestStructuralWriteGate()
    {
        std::puts("[5a] structural active-set write gate");
        using namespace DisplayConvergence;
        DisplayWriteGateState st;
        auto r0 = EvaluateOsDisplayChange(st, { { "UID4352", 0 } }, false);
        CHECK(r0.action == OsDisplayChangeGateAction::InitialBaseline && st.hasInitialized);

        // 活跃集增加：即使抑制计时器早已过期，也必须 ActiveSetChanged 且不放行写入
        auto r1 = EvaluateOsDisplayChange(st, { { "UID4352", 0 }, { "UID4354", 90 } }, false);
        CHECK(r1.action == OsDisplayChangeGateAction::ActiveSetChanged);
        CHECK(!r1.AllowsConstantWrite());
        CHECK(r1.addedKeys == std::vector<std::string>{ "uid4354" });

        // 活跃集减少
        auto r2 = EvaluateOsDisplayChange(st, { { "UID4354", 90 } }, false);
        CHECK(r2.action == OsDisplayChangeGateAction::ActiveSetChanged);
        CHECK(r2.removedKeys == std::vector<std::string>{ "uid4352" });

        // 同一集合 + 抑制窗口内 → Suppressed
        auto r3 = EvaluateOsDisplayChange(st, { { "UID4354", 90 } }, true);
        CHECK(r3.action == OsDisplayChangeGateAction::SuppressedWindow && !r3.AllowsConstantWrite());

        // 窗口外同集合：稳态编辑；key 大小写不敏感；旋转变化被检出
        auto r4 = EvaluateOsDisplayChange(st, { { "uid4354", 270 } }, false);
        CHECK(r4.action == OsDisplayChangeGateAction::AllowStationaryOsEdit && r4.AllowsConstantWrite());
        CHECK(r4.rotationChangedKeys == std::vector<std::string>{ "uid4354" });
        CHECK(st.lastStableRotations.at("uid4354") == 270);
        auto r5 = EvaluateOsDisplayChange(st, { { "UID4354", 270 } }, false);
        CHECK(r5.action == OsDisplayChangeGateAction::AllowStationaryOsEdit && r5.rotationChangedKeys.empty());
    }

    void TestStationaryEditAndSandwich()
    {
        std::puts("[5b] stationary OS edit: sibling sync, rotation, cross-host sandwich axis freeze");
        using namespace DisplayConvergence;
        auto topo = MakeTopology(kWin, kWin);
        std::string const winLand = MakeRememberedDisplayOriginKey(kWin, "UID4352");
        std::string const macLand = MakeRememberedDisplayOriginKey(kMac, "MAC4352");
        std::string const winPort = MakeRememberedDisplayOriginKey(kWin, "UID4354");
        std::string const macPort = MakeRememberedDisplayOriginKey(kMac, "MAC4354");

        // —— 非夹心：两块屏都在 Windows，仅 Windows 邻居 ——
        {
            OriginMap origins = MakeCanonicalOrigins();
            PeerProtocol::UnifiedWorkspaceLayout layout{};
            layout.displays = {
                Placement(kWin, "UID4354", -293.0, -130.0, 336.0, 597.0, 90),
                Placement(kWin, "UID4352", 43.0, 0.0, 597.0, 336.0, 0),
            };
            auto sandwich = DetectCrossHostSandwich({ "UID4354", "UID4352" }, kWin, origins, layout, &topo);
            CHECK(!sandwich.xSandwiched && !sandwich.ySandwiched);

            // 用户把横屏下移 40mm
            std::vector<PeerProtocol::UnifiedDisplayPlacement> observed = {
                Placement(kWin, "UID4354", -293.0, -130.0, 336.0, 597.0, 90),
                Placement(kWin, "UID4352", 43.0, 40.0, 597.0, 336.0, 0),
            };
            auto res = ApplyStationaryOsChangeWithSandwichGuard(origins, kWin, observed, layout, &topo, 5000);
            CHECK(res.changed);
            CHECK(Near(origins.at(winLand).yMm, 40.0) && Near(origins.at(winLand).xMm, 43.0));
            CHECK(origins.at(winLand).updatedAtMs == 5000);
            // Mac 兄弟中心对齐跟随（未抹除，保留自身 599.3×337 / 旋转）
            CHECK(origins.count(macLand) == 1u);
            CHECK(Near(origins.at(macLand).xMm, 43.0 + (597.0 - 599.3) * 0.5, 0.06));
            CHECK(Near(origins.at(macLand).yMm, 40.0 + (336.0 - 337.0) * 0.5, 0.06));
            CHECK(origins.at(macLand).widthMm == 599.3 && origins.at(macLand).heightMm == 337.0);
            // 另一块未动的屏及其兄弟保持
            CHECK(Near(origins.at(winPort).xMm, -293.0) && origins.count(macPort) == 1u);

            // 稳态旋转编辑：竖屏 90 → 270
            observed[0] = Placement(kWin, "UID4354", -293.0, -130.0, 336.0, 597.0, 270);
            auto rot = ApplyStationaryOsChangeWithSandwichGuard(origins, kWin, observed, layout, &topo, 6000);
            CHECK(rot.changed);
            CHECK(origins.at(winPort).rotationDegrees == 270);
            CHECK(origins.at(macPort).rotationDegrees == 270); // 严格托管：兄弟旋转随权威屏强制同步
        }

        // —— P1-3 夹心（Mac-Win-Mac）：[Portrait(-293, Mac)] - [Landscape(43, Win)] - [MacBook(642, Mac)] ——
        // local–peer–local：从 Mac 视角两块 Mac 屏中间夹着 Win 横屏 → xSandwiched == true；
        // 从 Win 视角仅 1 块 Win 屏 → 不存在本机双屏间距坍缩，xSandwiched == false。
        {
            auto macWinMacTopo = MakeTopology(/*portOwner=*/kMac, /*landOwner=*/kWin);
            OriginMap origins = MakeCanonicalOrigins();
            PeerProtocol::UnifiedWorkspaceLayout layout{};
            layout.displays = {
                Placement(kMac, "MAC4354", -293.0, -130.0, 336.0, 597.0, 90),
                Placement(kWin, "UID4352", 43.0, 0.0, 597.0, 336.0, 0),
                Placement(kMac, "mac-builtin", 642.0, 100.0, 301.2, 195.6, 0),
            };
            auto macAxes = DetectCrossHostSandwich({ "MAC4354", "mac-builtin" }, kMac, origins, layout, &macWinMacTopo);
            CHECK(macAxes.xSandwiched && !macAxes.ySandwiched);
            auto winAxes = DetectCrossHostSandwich({ "UID4352" }, kWin, origins, layout, &macWinMacTopo);
            CHECK(!winAxes.xSandwiched && !winAxes.ySandwiched);
        }

        // —— P1-3 夹心（Win-Mac-Win）：[WinLeft(-293, Win)] - [MacMid(43, Mac)] - [WinRight(642, Win)] ——
        {
            std::string const winLeft = MakeRememberedDisplayOriginKey(kWin, "WinLeft");
            std::string const macMid = MakeRememberedDisplayOriginKey(kMac, "MacMid");
            std::string const winRight = MakeRememberedDisplayOriginKey(kWin, "WinRight");
            OriginMap origins;
            origins[winLeft] = { -293.0, -130.0, 1000, 336.0, 597.0, 90 };
            origins[macMid] = { 43.0, 0.0, 1000, 597.0, 336.0, 0 };
            origins[winRight] = { 642.0, 100.0, 1000, 301.2, 195.6, 0 };
            PeerProtocol::UnifiedWorkspaceLayout layout{};
            layout.displays = {
                Placement(kWin, "WinLeft", -293.0, -130.0, 336.0, 597.0, 90),
                Placement(kMac, "MacMid", 43.0, 0.0, 597.0, 336.0, 0),
                Placement(kWin, "WinRight", 642.0, 100.0, 301.2, 195.6, 0),
            };
            auto axes = DetectCrossHostSandwich({ "WinLeft", "WinRight" }, kWin, origins, layout, nullptr);
            CHECK(axes.xSandwiched && !axes.ySandwiched);

            // Windows 稳态编辑：OS 闭合中间空隙（报告 WinRight x=43），用户把 WinRight 垂直下移 +40mm（y=140）
            std::vector<PeerProtocol::UnifiedDisplayPlacement> observed = {
                Placement(kWin, "WinLeft", -293.0, -130.0, 336.0, 597.0, 90),
                Placement(kWin, "WinRight", 43.0, 140.0, 301.2, 195.6, 0),
            };
            auto res = ApplyStationaryOsChangeWithSandwichGuard(origins, kWin, observed, layout, nullptr, 7000);
            CHECK(res.changed);
            CHECK(Near(origins.at(winLeft).xMm, -293.0));  // x 冻结
            CHECK(Near(origins.at(winRight).xMm, 642.0));  // x 冻结，不被 OS 坍缩覆盖
            CHECK(Near(origins.at(winRight).yMm, 140.0));  // 仅应用 ΔY
            CHECK(res.frozenAxesByKey.at("winright").xSandwiched);
            CHECK(Near(origins.at(macMid).xMm, 43.0));     // 中间对端屏纹丝不动

            // 夹心下的旋转更新依然生效（尺寸朝向随旋转更新，x 仍冻结）
            observed[1] = Placement(kWin, "WinRight", 43.0, 140.0, 195.6, 301.2, 90);
            ApplyStationaryOsChangeWithSandwichGuard(origins, kWin, observed, layout, nullptr, 8000);
            CHECK(origins.at(winRight).rotationDegrees == 90 && Near(origins.at(winRight).xMm, 642.0));
            CHECK(Near(origins.at(winRight).widthMm, 195.6) && Near(origins.at(winRight).heightMm, 301.2));
        }

        // —— P1-3 y 夹心（WinTop - MacMid - WinBot，local–peer–local 垂直夹心） ——
        {
            std::string const winTop = MakeRememberedDisplayOriginKey(kWin, "TOP");
            std::string const winBot = MakeRememberedDisplayOriginKey(kWin, "BOT");
            OriginMap origins;
            origins[winTop] = { 0.0, 0.0, 10, 500.0, 340.0, 0 };
            origins[MakeRememberedDisplayOriginKey(kMac, "MID")] = { 0.0, 340.0, 10, 500.0, 300.0, 0 };
            origins[winBot] = { 0.0, 640.0, 10, 500.0, 300.0, 0 };
            PeerProtocol::UnifiedWorkspaceLayout layout{};
            layout.displays = {
                Placement(kWin, "TOP", 0.0, 0.0, 500.0, 340.0, 0),
                Placement(kMac, "MID", 0.0, 340.0, 500.0, 300.0, 0),
                Placement(kWin, "BOT", 0.0, 640.0, 500.0, 300.0, 0),
            };
            auto axes = DetectCrossHostSandwich({ "TOP", "BOT" }, kWin, origins, layout, nullptr);
            CHECK(axes.ySandwiched && !axes.xSandwiched);
            std::vector<PeerProtocol::UnifiedDisplayPlacement> observed = {
                Placement(kWin, "TOP", 0.0, 0.0, 500.0, 340.0, 0),
                Placement(kWin, "BOT", 25.0, 340.0, 500.0, 300.0, 0), // OS 闭合垂直空隙到 y=340，水平平移 +25mm
            };
            ApplyStationaryOsChangeWithSandwichGuard(origins, kWin, observed, layout, nullptr, 20);
            auto const& b = origins.at(winBot);
            CHECK(Near(b.xMm, 25.0) && Near(b.yMm, 640.0)); // 保留 ΔX，冻结 Y
        }

        // —— P2-11：mergedGroup 兄弟端点不得被误判为夹心对端屏 ——
        {
            auto siblingTopo = MakeTopology(kWin, kWin);
            OriginMap origins = MakeCanonicalOrigins();
            origins[MakeRememberedDisplayOriginKey(kWin, "WinFarRight")] = { 642.0, 100.0, 1000, 301.2, 195.6, 0 };
            PeerProtocol::UnifiedWorkspaceLayout layout{};
            layout.displays = {
                Placement(kWin, "UID4354", -293.0, -130.0, 336.0, 597.0, 90),
                Placement(kWin, "UID4352", 43.0, 0.0, 597.0, 336.0, 0),
                Placement(kMac, "MAC4352", 41.9, -0.5, 599.3, 337.0, 0), // g-land 的对端兄弟残留
                Placement(kWin, "WinFarRight", 642.0, 100.0, 301.2, 195.6, 0),
            };
            auto axes = DetectCrossHostSandwich({ "UID4354", "UID4352", "WinFarRight" }, kWin, origins, layout, &siblingTopo);
            CHECK(!axes.xSandwiched && !axes.ySandwiched);
        }
    }

    // ---------------------------------------------------------------------------------------------
    // 6. Level-triggered reconcile
    // ---------------------------------------------------------------------------------------------
    PeerProtocol::PeerHostTopology WinTopo(bool landActive, bool portActive, int portRot, int landRot = 0)
    {
        PeerProtocol::PeerHostTopology t{};
        t.hostId = kWin;
        t.hostName = "PC";
        t.os = "windows";
        t.displays.push_back(MakeDesc("UID4352", 0, 0, 3840, 2160, 597.0, 336.0, landRot, true, false, landActive));
        t.displays.push_back(MakeDesc("UID4354", 3840, 0,
            portRot == 0 ? 3840 : 2160, portRot == 0 ? 2160 : 3840,
            portRot == 0 ? 597.0 : 336.0, portRot == 0 ? 336.0 : 597.0, portRot, false, false, portActive));
        for (auto const& d : t.displays) if (d.isActive) ++t.activeDisplayCount;
        return t;
    }

    PeerProtocol::PeerHostTopology MacTopo(bool landActive, bool portActive)
    {
        PeerProtocol::PeerHostTopology t{};
        t.hostId = kMac;
        t.hostName = "Mac";
        t.os = "macos";
        t.displays.push_back(MakeDesc("mac-builtin", 0, 0, 1512, 982, 301.2, 195.6, 0, true, true));
        t.displays.push_back(MakeDesc("MAC4352", 1512, 0, 1920, 1080, 599.3, 337.0, 0, false, false, landActive));
        t.displays.push_back(MakeDesc("MAC4354", -1440, 0, 1440, 2560, 337.0, 599.3, 90, false, false, portActive));
        for (auto const& d : t.displays) if (d.isActive) ++t.activeDisplayCount;
        return t;
    }

    void TestPlaceholderSwitchBackAndHpdGhost()
    {
        std::puts("[6] 0-screen placeholder -> single-screen switch-back + HPD ghost resurrection");
        using namespace DisplayConvergence;
        OriginMap origins = MakeCanonicalOrigins();

        // 双外接屏都移交 Mac；Windows 被迫保留 UID4352 横屏为唯一占位屏。随后用户只把 UID4354 竖屏切回 Windows。
        auto topo = MakeTopology(/*portOwner=*/kWin, /*landOwner=*/kMac, 9);
        auto winTopo = WinTopo(/*landActive=*/true, /*portActive=*/false, 90);
        auto macTopo = std::optional<PeerProtocol::PeerHostTopology>(MacTopo(true, false));

        auto plan = ComputeLevelTriggeredDesiredDisplays(topo, kWin, winTopo, macTopo, origins);
        CHECK(plan.desiredReconnectKeys == std::vector<std::string>{ "UID4354" });
        CHECK(plan.excludedOffHostKeys == std::unordered_set<std::string>{ "uid4352" });
        CHECK(plan.expectedRotationByKey.at("UID4354") == 90);
        CHECK(plan.expectedRotationByKey.at("UID4352") == 0);
        CHECK(plan.nonDesiredOffHostKeys == std::vector<std::string>{ "UID4352" });
        CHECK(plan.rotationMismatches.empty());
        CHECK(plan.topologyRevision == 9u);
        // 此刻仅 1 个活跃屏：反无头保护 → 不得断开唯一占位屏
        CHECK(ComputePostReconnectDisconnectKeys(plan, 1).empty());

        // 完整多步：重连后 OS 瞬时上报 0°（横屏）→ 旋转纠正；刷新后 2 屏 → 立即断开占位屏
        {
            auto sim = winTopo;
            auto trace = SimulateReconcilePass(topo, kWin, sim, macTopo, origins, /*transientRotation=*/0);
            CHECK(trace.reconnected == std::vector<std::string>{ "UID4354" });
            CHECK(trace.refreshedActiveLocalCount == 2);
            CHECK(trace.correctedRotations.size() == 1u);
            if (!trace.correctedRotations.empty())
            {
                CHECK(trace.correctedRotations[0].displayKey == "UID4354");
                CHECK(trace.correctedRotations[0].observedRotation == 0);
                CHECK(trace.correctedRotations[0].expectedRotation == 90);
            }
            CHECK(trace.postDisconnected == std::vector<std::string>{ "UID4352" });
            // 终态：仅 UID4354 活跃且为竖屏 90°
            int active = 0;
            for (auto const& d : sim.displays)
            {
                if (!d.isActive) continue;
                ++active;
                CHECK(d.displayKey == "UID4354" && d.rotationDegrees == 90);
            }
            CHECK(active == 1 && sim.activeDisplayCount == 1);
        }

        // 电平触发直接用例：刷新后 {UID4352, UID4354} 且 UID4354 瞬时 0°
        {
            auto refreshedTopo = WinTopo(true, true, 0);
            auto refreshed = ComputeLevelTriggeredDesiredDisplays(topo, kWin, refreshedTopo, macTopo, origins);
            CHECK(refreshed.rotationMismatches.size() == 1u);
            if (!refreshed.rotationMismatches.empty())
            {
                CHECK(refreshed.rotationMismatches[0] == (RotationMismatch{ "UID4354", 0, 90 }));
            }
            CHECK(ComputePostReconnectDisconnectKeys(refreshed, 2) == std::vector<std::string>{ "UID4352" });
            // 期望活跃集仅 UID4354
            auto desired = ComputeDesiredLocalActiveKeys(refreshed, refreshedTopo);
            CHECK(desired == std::unordered_set<std::string>{ "uid4354" });
            // 投影就绪：UID4354 尚未出现 → 推迟；超时 → 放行
            auto early = EvaluateOsProjectionReadiness(desired, { "uid4352" }, 300);
            CHECK(early.action == OsProjectionReadinessAction::DeferPendingMissing);
            CHECK(early.missingKeys == std::vector<std::string>{ "uid4354" });
            auto late = EvaluateOsProjectionReadiness(desired, { "uid4352" }, 1800);
            CHECK(late.action == OsProjectionReadinessAction::ReadyToProject && late.timedOut);
            auto ok = EvaluateOsProjectionReadiness(desired, { "UID4354" }, 10, kOsProjectionMaxWaitMs, true);
            CHECK(ok.action == OsProjectionReadinessAction::ReadyToProject && ok.missingKeys.empty() && ok.isSandwiched);
            // P2-2: 唤醒中尚未出现在 localTopo 的本机合并组端点仍计入期望活跃集，推迟 OS 投影
            PeerProtocol::PeerHostTopology wakingWinTopo{};
            wakingWinTopo.hostId = kWin;
            wakingWinTopo.hostName = "PC";
            wakingWinTopo.os = "windows";
            wakingWinTopo.displays.push_back(MakeDesc("UID4352", 0, 0, 3840, 2160, 597.0, 336.0, 0, true, false, true));
            wakingWinTopo.activeDisplayCount = 1;
            auto wakingPlan = ComputeLevelTriggeredDesiredDisplays(topo, kWin, wakingWinTopo, macTopo, origins);
            CHECK(wakingPlan.desiredLocalOwnerKeys == std::unordered_set<std::string>{ "uid4354" });
            auto wakingDesired = ComputeDesiredLocalActiveKeys(wakingPlan, wakingWinTopo);
            CHECK(wakingDesired == std::unordered_set<std::string>{ "uid4354" });
            auto wakingReadiness = EvaluateOsProjectionReadiness(wakingDesired, { "uid4352" }, 200);
            CHECK(wakingReadiness.action == OsProjectionReadinessAction::DeferPendingMissing);
            CHECK(wakingReadiness.missingKeys == std::vector<std::string>{ "uid4354" });
        }

        // —— HPD 幽灵复活：UID4352 属于 Mac（Mac 端活跃），DP HPD 毛刺把它复活在 Windows ——
        {
            auto ghostTopo = WinTopo(true, true, 90);
            auto ghostPlan = ComputeLevelTriggeredDesiredDisplays(topo, kWin, ghostTopo, macTopo, origins);
            CHECK(ghostPlan.nonDesiredOffHostKeys == std::vector<std::string>{ "UID4352" });
            CHECK(ghostPlan.desiredReconnectKeys.empty());
            CHECK(ghostPlan.excludedOffHostKeys.count("uid4352") == 1u);
            CHECK(ComputePostReconnectDisconnectKeys(ghostPlan, 2) == std::vector<std::string>{ "UID4352" });

            // P1-1: 仅凭静态端口 confirmed == true（对端未确认活跃且未传入 confirmedSwitchedGroupIds）绝不得断开！
            auto macQuiet = std::optional<PeerProtocol::PeerHostTopology>(MacTopo(false, false));
            auto unconfirmedPlan = ComputeLevelTriggeredDesiredDisplays(topo, kWin, ghostTopo, macQuiet, origins);
            CHECK(unconfirmedPlan.nonDesiredOffHostKeys.empty());
            CHECK(unconfirmedPlan.excludedOffHostKeys.count("uid4352") == 1u);

            // P1-1: 显式传入当前 revision 的 confirmedSwitchedGroupIds 且非手动归属 → 即使对端暂未上报也断开
            auto hwConfirmedPlan = ComputeLevelTriggeredDesiredDisplays(
                topo, kWin, ghostTopo, macQuiet, origins, {}, { "g-land" });
            CHECK(hwConfirmedPlan.nonDesiredOffHostKeys == std::vector<std::string>{ "UID4352" });

            // 手动归属模式 → 即使对端活跃或传入 confirmedSwitchedGroupIds 也不得断开
            auto manualTopo = topo;
            manualTopo.manualAttributionOnly = true;
            auto manualPlan = ComputeLevelTriggeredDesiredDisplays(
                manualTopo, kWin, ghostTopo, macTopo, origins, {}, { "g-land" });
            CHECK(manualPlan.nonDesiredOffHostKeys.empty());
            CHECK(manualPlan.excludedOffHostKeys.count("uid4352") == 1u);

            // 待提交硬件切换组 / 显式拆分对 → 不判为 nonDesired
            auto pendingPlan = ComputeLevelTriggeredDesiredDisplays(topo, kWin, ghostTopo, macTopo, origins, { "g-land" });
            CHECK(pendingPlan.nonDesiredOffHostKeys.empty());
            auto splitTopo = topo;
            splitTopo.splitPairs = { PhysicalTopology::CanonicalSplitPairKey(kWin + "|UID4352", kMac + "|MAC4352") };
            auto splitPlan = ComputeLevelTriggeredDesiredDisplays(splitTopo, kWin, ghostTopo, macTopo, origins);
            CHECK(splitPlan.nonDesiredOffHostKeys.empty());

            // 退避器：CCD 软断开反复失败时不得无限忙循环
            HpdReconnectBackoffTracker tracker(4);
            tracker.ObserveTopologyRevision(topo.revision);
            int64_t t = 0;
            int attempts = 0;
            for (int guard = 0; guard < 200; ++guard, t += 500)
            {
                auto keys = tracker.FilterAttemptable(ghostPlan.nonDesiredOffHostKeys, t);
                for (auto const& k : keys)
                {
                    ++attempts;
                    tracker.RecordFailure(k, t); // CCD 持续失败
                }
            }
            CHECK(attempts == 4);                   // 单拓扑版本内最多 4 次
            CHECK(tracker.IsExhausted("uid4352"));
            CHECK(!tracker.ShouldAttempt("UID4352", t + 1'000'000));
            // 拓扑版本变化 → 清零重新允许
            CHECK(tracker.ObserveTopologyRevision(topo.revision + 1));
            CHECK(tracker.ShouldAttempt("UID4352", t));
            // 成功清零（无时间戳旧接口）
            tracker.RecordFailure("UID4352", 0);
            CHECK(!tracker.ShouldAttempt("UID4352", 100));
            tracker.RecordSuccess("uid4352");
            CHECK(tracker.ShouldAttempt("UID4352", 100) && tracker.FailureCount("UID4352") == 0);

            // P1-2: 快速断开 → HPD 幽灵复活循环必须受指数退避与上限 4 次封顶约束
            HpdReconnectBackoffTracker resurrectTracker(4);
            uint64_t const rev = topo.revision;
            int64_t rt = 1000;
            int disconnectLoops = 0;
            for (int guard = 0; guard < 200; ++guard, rt += 500)
            {
                // 同 revision 重复观测不得清零快速复活计数
                CHECK(!resurrectTracker.ObserveTopologyRevision(rev) || guard == 0);
                if (resurrectTracker.CanAttempt("UID4352", rev, rt))
                {
                    ++disconnectLoops;
                    resurrectTracker.RecordSuccess("UID4352", rev, rt);
                }
            }
            CHECK(disconnectLoops == 4);
            CHECK(resurrectTracker.IsExhausted("uid4352"));
            CHECK(resurrectTracker.ResurrectionCount("UID4352") == 4);
            CHECK(!resurrectTracker.CanAttempt("UID4352", rev, rt));

            // 干净断开维持 >= 30s 后允许重置复活计数
            HpdReconnectBackoffTracker cleanResetTracker(4);
            CHECK(cleanResetTracker.CanAttempt("UID4352", rev, 1000));
            cleanResetTracker.RecordSuccess("UID4352", rev, 1000);
            // 500ms 后快速复活 → 记 1 次 strike 并退避 1500ms
            CHECK(!cleanResetTracker.CanAttempt("UID4352", rev, 1500));
            CHECK(cleanResetTracker.ResurrectionCount("UID4352") == 1);
            // 退避结束（3000ms）后再次断开成功，随后保持干净断开 >= 30s（至 35000ms）→ 清零 strike 并立即放行
            CHECK(cleanResetTracker.CanAttempt("UID4352", rev, 3000));
            cleanResetTracker.RecordSuccess("UID4352", rev, 3000);
            CHECK(cleanResetTracker.CanAttempt("UID4352", rev, 35000));
            CHECK(cleanResetTracker.ResurrectionCount("UID4352") == 0);
        }

        CHECK(HpdReconnectBackoffTracker::BackoffMsForFailures(1) == 1500);
        CHECK(HpdReconnectBackoffTracker::BackoffMsForFailures(2) == 3000);
        CHECK(HpdReconnectBackoffTracker::BackoffMsForFailures(3) == 6000);
        CHECK(HpdReconnectBackoffTracker::BackoffMsForFailures(4) == 12000);
        CHECK(HpdReconnectBackoffTracker::BackoffMsForFailures(5) == 15000);
        CHECK(HpdReconnectBackoffTracker::BackoffMsForFailures(30) == 15000);
        CHECK(HpdReconnectBackoffTracker::BackoffMsForFailures(0) == 0);

        // 反无头：绝不断开最后一个活跃屏
        LevelTriggeredReconcilePlan both;
        both.nonDesiredOffHostKeys = { "A", "B" };
        CHECK(ComputePostReconnectDisconnectKeys(both, 0).empty());
        CHECK(ComputePostReconnectDisconnectKeys(both, 1).empty());
        CHECK(ComputePostReconnectDisconnectKeys(both, 2).size() == 1u);
        CHECK(ComputePostReconnectDisconnectKeys(both, 3).size() == 2u);
    }
    // ---------------------------------------------------------------------------------------------
    // 7. CCD 旋转记忆 API（非 Win32 桩：验证 API 形状 / 默认参数源码兼容 / 缓存语义）
    // ---------------------------------------------------------------------------------------------
    void TestKnownRotationCacheAndApiCompat()
    {
        std::puts("[7] SystemDisplay known-rotation cache + extended API source compatibility");
        auto& mgr = SystemDisplay::CcdSoftDisconnectManager::Instance();
        std::wstring const keyA = L"\\\\?\\DISPLAY#RTK2A33#ABC#{e6f07b5f}";
        CHECK(!mgr.GetKnownDisplayRotation(keyA).has_value());
        mgr.SetKnownDisplayRotation(keyA, 90);
        CHECK(mgr.GetKnownDisplayRotation(keyA) == std::optional<int>(90));
        // 稳定键大小写不敏感；旋转归一化
        std::wstring lower = keyA;
        for (auto& ch : lower) if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
        CHECK(mgr.GetKnownDisplayRotation(lower) == std::optional<int>(90));
        mgr.SetKnownDisplayRotation(keyA, -90);
        CHECK(mgr.GetKnownDisplayRotation(keyA) == std::optional<int>(270));
        mgr.SetKnownDisplayRotation(keyA, 450);
        CHECK(mgr.GetKnownDisplayRotation(keyA) == std::optional<int>(90));
        mgr.SetKnownDisplayRotation(L"", 90);
        CHECK(!mgr.GetKnownDisplayRotation(L"").has_value());

        // ApplyDisplayRotation（桩）返回 true 并记忆旋转；ApplyDisplayOrigins 保持缺省 saveToDatabase 兼容
        std::wstring const keyB = L"\\\\?\\DISPLAY#RTK2A33#DEF#{e6f07b5f}";
        CHECK(SystemDisplay::ApplyDisplayRotation(L"\\\\.\\DISPLAY2", keyB, 270));
        CHECK(mgr.GetKnownDisplayRotation(keyB) == std::optional<int>(270));
        CHECK(SystemDisplay::ApplyDisplayRotation(L"\\\\.\\DISPLAY2", keyB, 0, true));
        CHECK(mgr.GetKnownDisplayRotation(keyB) == std::optional<int>(0));
        std::vector<SystemDisplay::DisplayOriginUpdate> const noUpdates;
        (void)SystemDisplay::ApplyDisplayOrigins(noUpdates);
        (void)SystemDisplay::ApplyDisplayOrigins(noUpdates, false);

        // 旧调用形态（仅 stableKey / diag）依旧可编译；新形态携带期望旋转 + 排除集
        SystemDisplay::CcdOperationDiagnostics diag;
        CHECK(!mgr.SoftReconnect(keyA));
        CHECK(!mgr.SoftReconnect(keyA, &diag));
        CHECK(!mgr.EnsureTargetActive(keyA, &diag));
        CHECK(!mgr.SoftReconnect(keyA, &diag, 90, { keyB }));
        CHECK(!mgr.EnsureTargetActive(keyA, &diag, std::optional<int>(270), { keyB }));
    }

    // ---------------------------------------------------------------------------------------------
    // 8. 校准期入站 applyToSystem=false 与 user_commit 权威落盘闭环
    // ---------------------------------------------------------------------------------------------
    void TestCalibrationAuthoritativeSyncUpdatesInactiveSibling()
    {
        std::puts("[8] calibration inbound (applyToSystem=false) & user_commit preserve mergedGroup sibling center");
        std::string const winPortKey = MakeRememberedDisplayOriginKey(kWin, "UID4354");
        std::string const macPortKey = MakeRememberedDisplayOriginKey(kMac, "MAC4354");
        std::string const winLandKey = MakeRememberedDisplayOriginKey(kWin, "UID4352");
        std::string const macLandKey = MakeRememberedDisplayOriginKey(kMac, "MAC4352");

        // 8a. 校准期收到 applyToSystem=false 的远端 0x11：仍须触发 RecordAuthoritativeDisplayConstants，
        //     同步更新 mergedGroup 中非活跃兄弟槽位中心，切源后 100% 保留。
        {
            auto topoWinOwnsAll = MakeTopology(/*portOwner=*/kWin, /*landOwner=*/kWin, 5);
            OriginMap origins = MakeCanonicalOrigins();

            PeerProtocol::UnifiedWorkspaceLayout remote{};
            remote.updatedAtMs = 5000;
            remote.updatedByHostId = kMac;
            remote.applyToSystem = false; // 校准期远端 0x11 典型标记
            remote.displays = {
                Placement(kWin, "UID4354", -293.0, -80.0, 336.0, 597.0, 90), // 下移 +50mm
                Placement(kWin, "UID4352", 43.0, 0.0, 597.0, 336.0, 0),
                Placement(kMac, "mac-builtin", 642.0, 100.0, 301.2, 195.6, 0),
            };

            PeerProtocol::RecordAuthoritativeDisplayConstants(origins, remote, &topoWinOwnsAll, remote.updatedAtMs);
            CHECK(Near(origins.at(winPortKey).yMm, -80.0));
            CHECK(origins.at(winPortKey).updatedAtMs == 5000);
            CHECK(origins.count(macPortKey) == 1u);
            // 兄弟 MAC4354 (337.0 x 599.3) 共享槽位中心对齐到 win#UID4354，且保留自身尺寸/旋转
            double const expectedWinCenterY = -80.0 + 597.0 * 0.5;
            double const macCenterY = origins.at(macPortKey).yMm + origins.at(macPortKey).heightMm * 0.5;
            CHECK(Near(macCenterY, expectedWinCenterY, 0.1));
            CHECK(Near(origins.at(macPortKey).widthMm, 337.0));
            CHECK(Near(origins.at(macPortKey).heightMm, 599.3));
            CHECK(origins.at(macPortKey).rotationDegrees == 90);
            CHECK(origins.at(macPortKey).updatedAtMs == 5000);

            // 随后将竖屏切源至 Mac，运行 SynthesizeOrMergeUnifiedLayout + 只读播种：新中心 100% 保留
            auto topoPortOnMac = MakeTopology(/*portOwner=*/kMac, /*landOwner=*/kWin, 6);
            PeerProtocol::PeerHostTopology winTopo{};
            winTopo.hostId = kWin;
            winTopo.os = "windows";
            winTopo.displays = { MakeDesc("UID4352", 0, 0, 3840, 2160, 597.0, 336.0, 0, true) };
            winTopo.activeDisplayCount = 1;
            PeerProtocol::PeerHostTopology macTopo{};
            macTopo.hostId = kMac;
            macTopo.os = "macos";
            macTopo.displays = {
                MakeDesc("mac-builtin", 0, 0, 1512, 982, 301.2, 195.6, 0, true, true),
                MakeDesc("MAC4354", -1440, -500, 1440, 2560, 337.0, 599.3, 90, false),
            };
            macTopo.activeDisplayCount = 2;

            auto afterSwitch = PeerLayout::SynthesizeOrMergeUnifiedLayout(
                remote, winTopo, macTopo, 6000, false, &origins, &topoPortOnMac);
            PeerProtocol::RecordInitialDisplayConstantsIfMissing(origins, afterSwitch, &topoPortOnMac);
            auto const* macPort = FindDisp(afterSwitch, kMac, "MAC4354");
            CHECK(macPort != nullptr);
            if (macPort)
            {
                CHECK(Near(macPort->yMm + macPort->heightMm * 0.5, expectedWinCenterY, 0.1));
            }
            CHECK(Near(origins.at(macPortKey).yMm + origins.at(macPortKey).heightMm * 0.5, expectedWinCenterY, 0.1));
        }

        // 8b. user_commit 无条件权威落盘（即使本机无同机多屏原点变化 m_calibrationHasIntraHostOriginChanges=false）
        {
            auto topoWinOwnsAll = MakeTopology(/*portOwner=*/kWin, /*landOwner=*/kWin, 5);
            OriginMap origins = MakeCanonicalOrigins();

            PeerProtocol::UnifiedWorkspaceLayout committed{};
            committed.updatedAtMs = 7000;
            committed.updatedByHostId = kWin;
            committed.applyToSystem = false;
            committed.displays = {
                Placement(kWin, "UID4354", -293.0, -130.0, 336.0, 597.0, 90),
                Placement(kWin, "UID4352", 43.0, 45.0, 597.0, 336.0, 0), // 下移 +45mm
                Placement(kMac, "mac-builtin", 642.0, 100.0, 301.2, 195.6, 0),
            };

            PeerProtocol::RecordAuthoritativeDisplayConstants(origins, committed, &topoWinOwnsAll, committed.updatedAtMs);
            double const expectedLandCenterY = 45.0 + 336.0 * 0.5;
            CHECK(Near(origins.at(winLandKey).yMm, 45.0));
            CHECK(Near(origins.at(macLandKey).yMm + origins.at(macLandKey).heightMm * 0.5, expectedLandCenterY, 0.1));
            CHECK(Near(origins.at(macLandKey).widthMm, 599.3));
            CHECK(Near(origins.at(macLandKey).heightMm, 337.0));
            CHECK(origins.at(macLandKey).rotationDegrees == 0);

            // 切源至 Mac 再切回 Windows，验证新槽位中心 100% 保留
            auto topoLandOnMac = MakeTopology(/*portOwner=*/kWin, /*landOwner=*/kMac, 6);
            PeerProtocol::PeerHostTopology winOne{};
            winOne.hostId = kWin;
            winOne.os = "windows";
            winOne.displays = { MakeDesc("UID4354", 0, 0, 2160, 3840, 336.0, 597.0, 90, true) };
            winOne.activeDisplayCount = 1;
            PeerProtocol::PeerHostTopology macTwo{};
            macTwo.hostId = kMac;
            macTwo.os = "macos";
            macTwo.displays = {
                MakeDesc("mac-builtin", 0, 0, 1512, 982, 301.2, 195.6, 0, true, true),
                MakeDesc("MAC4352", 1512, -200, 1920, 1080, 599.3, 337.0, 0, false),
            };
            macTwo.activeDisplayCount = 2;

            auto onMac = PeerLayout::SynthesizeOrMergeUnifiedLayout(
                committed, winOne, macTwo, 8000, false, &origins, &topoLandOnMac);
            PeerProtocol::RecordInitialDisplayConstantsIfMissing(origins, onMac, &topoLandOnMac);
            auto const* macLand = FindDisp(onMac, kMac, "MAC4352");
            CHECK(macLand != nullptr && Near(macLand->yMm + macLand->heightMm * 0.5, expectedLandCenterY, 0.1));

            PeerProtocol::PeerHostTopology winTwo{};
            winTwo.hostId = kWin;
            winTwo.os = "windows";
            winTwo.displays = {
                MakeDesc("UID4354", 0, 0, 2160, 3840, 336.0, 597.0, 90, true),
                MakeDesc("UID4352", 2160, 0, 3840, 2160, 597.0, 336.0, 0, false),
            };
            winTwo.activeDisplayCount = 2;
            PeerProtocol::PeerHostTopology macOne{};
            macOne.hostId = kMac;
            macOne.os = "macos";
            macOne.displays = { MakeDesc("mac-builtin", 0, 0, 1512, 982, 301.2, 195.6, 0, true, true) };
            macOne.activeDisplayCount = 1;

            auto backOnWin = PeerLayout::SynthesizeOrMergeUnifiedLayout(
                onMac, winTwo, macOne, 9000, false, &origins, &topoWinOwnsAll);
            PeerProtocol::RecordInitialDisplayConstantsIfMissing(origins, backOnWin, &topoWinOwnsAll);
            auto const* winLand = FindDisp(backOnWin, kWin, "UID4352");
            CHECK(winLand != nullptr && Near(winLand->yMm, 45.0, 0.1));
        }
    }

    // ---------------------------------------------------------------------------------------------
    // 9. Loop 3: 无状态权威锚定（消除 existing 状态棘轮）+ 无尺寸旧兄弟不污染
    // ---------------------------------------------------------------------------------------------
    void TestRealWorldRatchetRegressionBothLocalAndPeer()
    {
        std::puts("[9] Loop 3 real-world ratchet regression (local & peer surviving paths)");
        // 真实复现场景：RedMi 竖屏 (5.0, 574.4, 340.2×599.3, 90°) ↔ 三屏坍缩瞬态 0° (598.4×340.7)
        // 期望瞬态横屏中心对齐原点: (5.0 + (340.2 - 598.4)*0.5, 574.4 + (599.3 - 340.7)*0.5) = (-124.1, 703.7)
        // 期望恢复竖屏原点: 严格 (5.0, 574.4)，绝不出现 (134.1, 445.1) 或 (-124.1, 644.3)
        std::string const kRedMi = "REDMI-PORT-UUID";
        std::string const kAnchor = "ANCHOR-LAND";

        auto makeRedMi = [&](bool collapsed0) {
            auto d = collapsed0
                ? MakeDesc(kRedMi, 1512, 0, 3840, 2160, 598.4, 340.7, 0, false)
                : MakeDesc(kRedMi, 1512, 0, 2160, 3840, 340.2, 599.3, 90, false);
            d.serialNumber = 9001u; // 避免与 ANCHOR-LAND (serial 4352) 被误判为同一物理屏去重
            return d;
        };

        auto runSide = [&](bool testLocalPath) {
            std::string const owner = testLocalPath ? kMac : kWin;
            std::string const other = testLocalPath ? kWin : kMac;

            OriginMap origins;
            origins[MakeRememberedDisplayOriginKey(owner, kRedMi)] = { 5.0, 574.4, 1000, 340.2, 599.3, 90 };
            origins[MakeRememberedDisplayOriginKey(other, kAnchor)] = { 400.0, 0.0, 1000, 597.0, 336.0, 0 };

            PeerProtocol::PeerHostTopology anchorTopo{};
            anchorTopo.hostId = other;
            anchorTopo.os = testLocalPath ? "windows" : "macos";
            anchorTopo.displays = { MakeDesc(kAnchor, 0, 0, 3840, 2160, 597.0, 336.0, 0, true) };
            anchorTopo.activeDisplayCount = 1;

            auto makeOwnerTopo = [&](bool collapsed0) {
                PeerProtocol::PeerHostTopology t{};
                t.hostId = owner;
                t.os = testLocalPath ? "macos" : "windows";
                t.displays = {
                    MakeDesc("OWNER-BASE", 0, 0, 1512, 982, 301.2, 195.6, 0, true, true),
                    makeRedMi(collapsed0),
                };
                t.activeDisplayCount = 2;
                return t;
            };
            origins[MakeRememberedDisplayOriginKey(owner, "OWNER-BASE")] = { 0.0, 0.0, 1000, 301.2, 195.6, 0 };

            auto synth = [&](std::optional<PeerProtocol::UnifiedWorkspaceLayout> const& existing,
                             bool collapsed0, int64_t ts) {
                auto ownerTopo = makeOwnerTopo(collapsed0);
                if (testLocalPath)
                {
                    return PeerLayout::SynthesizeOrMergeUnifiedLayout(
                        existing, ownerTopo, anchorTopo, ts, false, &origins, nullptr);
                }
                return PeerLayout::SynthesizeOrMergeUnifiedLayout(
                    existing, anchorTopo, ownerTopo, ts, false, &origins, nullptr);
            };

            PeerProtocol::UnifiedWorkspaceLayout initial{};
            initial.updatedAtMs = 1000;
            initial.updatedByHostId = owner;
            initial.displays = {
                Placement(owner, "OWNER-BASE", 0.0, 0.0, 301.2, 195.6, 0),
                Placement(owner, kRedMi, 5.0, 574.4, 340.2, 599.3, 90),
                Placement(other, kAnchor, 400.0, 0.0, 597.0, 336.0, 0),
            };
            auto layout = synth(initial, false, 1100);
            auto const* p0 = FindDisp(layout, owner, kRedMi);
            CHECK(p0 != nullptr && Near(p0->xMm, 5.0, 0.001) && Near(p0->yMm, 574.4, 0.001));

            for (int round = 0; round < 5; ++round)
            {
                int64_t const base = 2000 + round * 100;
                // 场景 A：常规连续坍缩 → 恢复
                layout = synth(layout, true, base + 1);
                auto const* l1 = FindDisp(layout, owner, kRedMi);
                CHECK(l1 != nullptr && Near(l1->xMm, -124.1, 0.001) && Near(l1->yMm, 703.7, 0.001));

                // 场景 B：0x11 中途把 existing 覆写为 (5.0, 574.4, 598.4×340.7) —— 旧实现会触发棘轮跳至 (134.1, 445.1)
                auto overwrittenWrongOrigin = layout;
                for (auto& d : overwrittenWrongOrigin.displays)
                {
                    if (d.hostId == owner && d.displayKey == kRedMi)
                    {
                        d.xMm = 5.0;
                        d.yMm = 574.4;
                        d.widthMm = 598.4;
                        d.heightMm = 340.7;
                        d.rotationDegrees = 0;
                    }
                }
                auto stillCollapsedA = synth(overwrittenWrongOrigin, true, base + 2);
                auto const* lcA = FindDisp(stillCollapsedA, owner, kRedMi);
                CHECK(lcA != nullptr && Near(lcA->xMm, -124.1, 0.001) && Near(lcA->yMm, 703.7, 0.001));
                auto recoveredA = synth(overwrittenWrongOrigin, false, base + 3);
                auto const* lrA = FindDisp(recoveredA, owner, kRedMi);
                CHECK(lrA != nullptr && Near(lrA->xMm, 5.0, 0.001) && Near(lrA->yMm, 574.4, 0.001));

                // 场景 C：0x11 把 existing 覆写为 (-124.1, 703.7, 598.4×340.7) —— 后续 0° 与恢复 90° 均须无状态精确回归
                auto overwrittenCentered = layout;
                for (auto& d : overwrittenCentered.displays)
                {
                    if (d.hostId == owner && d.displayKey == kRedMi)
                    {
                        d.xMm = -124.1;
                        d.yMm = 703.7;
                        d.widthMm = 598.4;
                        d.heightMm = 340.7;
                        d.rotationDegrees = 0;
                    }
                }
                auto stillCollapsedB = synth(overwrittenCentered, true, base + 4);
                auto const* lcB = FindDisp(stillCollapsedB, owner, kRedMi);
                CHECK(lcB != nullptr && Near(lcB->xMm, -124.1, 0.001) && Near(lcB->yMm, 703.7, 0.001));
                auto recoveredB = synth(overwrittenCentered, false, base + 5);
                auto const* lrB = FindDisp(recoveredB, owner, kRedMi);
                CHECK(lrB != nullptr && Near(lrB->xMm, 5.0, 0.001) && Near(lrB->yMm, 574.4, 0.001));
                layout = recoveredB;
            }
        };

        runSide(true);  // local surviving branch
        runSide(false); // peer surviving branch
    }

    void TestSizelessLegacySiblingDoesNotPolluteOwnOrigin()
    {
        std::puts("[10] Loop 3 sizeless legacy sibling does not pretend sameOrientation or pollute ownRem");
        auto topo = MakeTopology(kMac, kWin, 10);
        // Replace endpoint keys to keep explicit clarity
        PeerProtocol::PhysicalTopologyConfig cfg{};
        cfg.revision = 10;
        cfg.updatedAtMs = 5000;
        PeerProtocol::PhysicalMergedGroup g{};
        g.groupId = "g-redmi";
        g.endpointKeys = { kMac + "|MAC4354", kWin + "|UID4354" };
        g.ports = { Port("p-mac", kMac, kMac + "|MAC4354"), Port("p-win", kWin, kWin + "|UID4354") };
        g.activePortId = "p-mac";
        cfg.mergedGroups = { g };

        OriginMap origins;
        origins[MakeRememberedDisplayOriginKey(kMac, "MAC4354")] = { 5.0, 574.4, 1000, 340.2, 599.3, 90 };
        // 更新但无尺寸的旧记录 #UID4354 (widthMm = 0, heightMm = 0) 位于 (999, 999)
        origins[MakeRememberedDisplayOriginKey(kWin, "UID4354")] = { 999.0, 999.0, 9000, 0.0, 0.0, -1 };
        origins[MakeRememberedDisplayOriginKey(kMac, "mac-builtin")] = { 400.0, 0.0, 1000, 301.2, 195.6, 0 };

        PeerProtocol::PeerHostTopology macTopo{};
        macTopo.hostId = kMac;
        macTopo.os = "macos";
        macTopo.displays = {
            MakeDesc("mac-builtin", 0, 0, 1512, 982, 301.2, 195.6, 0, true, true),
            MakeDesc("MAC4354", -1440, 0, 1440, 2560, 340.2, 599.3, 90, false),
        };
        macTopo.activeDisplayCount = 2;

        PeerProtocol::UnifiedWorkspaceLayout initial{};
        initial.updatedAtMs = 1000;
        initial.updatedByHostId = kMac;
        initial.displays = {
            Placement(kMac, "mac-builtin", 400.0, 0.0, 301.2, 195.6, 0),
            Placement(kMac, "MAC4354", 5.0, 574.4, 340.2, 599.3, 90),
        };

        // 正常朝向 (90°)：无尺寸兄弟不得触发位移覆盖
        auto normal = PeerLayout::SynthesizeOrMergeUnifiedLayout(
            initial, macTopo, std::nullopt, 10000, false, &origins, &cfg);
        auto const* n = FindDisp(normal, kMac, "MAC4354");
        CHECK(n != nullptr && Near(n->xMm, 5.0, 0.001) && Near(n->yMm, 574.4, 0.001));

        // 瞬时错误朝向 (0°, 598.4×340.7)：无尺寸兄弟不得假装 sameOrientation==true 劫持到 (999, 999)，
        // 而必须无状态中心对齐自身规范槽位 (-124.1, 703.7)。
        PeerProtocol::PeerHostTopology collapsed = macTopo;
        collapsed.displays[1] = MakeDesc("MAC4354", -1440, 0, 2560, 1440, 598.4, 340.7, 0, false);
        auto trans = PeerLayout::SynthesizeOrMergeUnifiedLayout(
            normal, collapsed, std::nullopt, 10010, false, &origins, &cfg);
        auto const* t = FindDisp(trans, kMac, "MAC4354");
        CHECK(t != nullptr && Near(t->xMm, -124.1, 0.001) && Near(t->yMm, 703.7, 0.001));

        // 恢复 90°：严格回到 (5.0, 574.4)
        auto back = PeerLayout::SynthesizeOrMergeUnifiedLayout(
            trans, macTopo, std::nullopt, 10020, false, &origins, &cfg);
        auto const* b = FindDisp(back, kMac, "MAC4354");
        CHECK(b != nullptr && Near(b->xMm, 5.0, 0.001) && Near(b->yMm, 574.4, 0.001));

        // 同样验证存在无尺寸 live sibling 时也不会误判位移覆盖 ownRem
        auto withSizelessLive = back;
        withSizelessLive.displays.push_back(Placement(kWin, "UID4354", 999.0, 999.0, 0.0, 0.0, 0));
        auto againstLive = PeerLayout::SynthesizeOrMergeUnifiedLayout(
            withSizelessLive, macTopo, std::nullopt, 10030, false, &origins, &cfg);
        auto const* al = FindDisp(againstLive, kMac, "MAC4354");
        CHECK(al != nullptr && Near(al->xMm, 5.0, 0.001) && Near(al->yMm, 574.4, 0.001));
        (void)topo;

        // 当 ownRem 缺失且同时存在带尺寸异朝向兄弟与更新的无尺寸兄弟时，带尺寸兄弟优先于无尺寸兄弟
        OriginMap noOwn;
        noOwn[MakeRememberedDisplayOriginKey(kWin, "UID4354")] = { 999.0, 999.0, 9000, 0.0, 0.0, -1 };
        noOwn[MakeRememberedDisplayOriginKey(kMac, "MAC4354-CROSS")] = { 10.0, 20.0, 1000, 597.0, 336.0, 0 };
        PeerProtocol::PhysicalTopologyConfig cfg3 = cfg;
        cfg3.mergedGroups[0].endpointKeys = { kMac + "|MAC4354", kWin + "|UID4354", kMac + "|MAC4354-CROSS" };
        auto fallback = PeerLayout::SynthesizeOrMergeUnifiedLayout(
            std::nullopt, macTopo, std::nullopt, 10040, false, &noOwn, &cfg3);
        auto const* fb = FindDisp(fallback, kMac, "MAC4354");
        double const expectedCrossX = std::round((10.0 + (597.0 - 340.2) * 0.5) * 10.0) / 10.0;
        double const expectedCrossY = std::round((20.0 + (336.0 - 599.3) * 0.5) * 10.0) / 10.0;
        CHECK(fb != nullptr && Near(fb->xMm, expectedCrossX, 0.001) && Near(fb->yMm, expectedCrossY, 0.001));
    }

    // ---------------------------------------------------------------------------------------------
    // 11. Loop 4: 全零 UUID / 非法 displayKey 清洗
    // ---------------------------------------------------------------------------------------------
    void TestGhostDisplayKeySanitization()
    {
        std::puts("[11] Loop 4 ghost all-zero UUID / invalid displayKey sanitization");
        CHECK(PeerProtocol::IsInvalidDisplayKey(""));
        CHECK(PeerProtocol::IsInvalidDisplayKey("   \t\r\n  "));
        CHECK(PeerProtocol::IsInvalidDisplayKey("00000000-0000-0000-0000-000000000000"));
        CHECK(PeerProtocol::IsInvalidDisplayKey("{00000000-0000-0000-0000-000000000000}"));
        CHECK(PeerProtocol::IsInvalidDisplayKey("  {00000000-0000-0000-0000-000000000000} \n"));
        CHECK(PeerProtocol::IsInvalidDisplayKey("0000:0000:00000000"));
        CHECK(!PeerProtocol::IsInvalidDisplayKey("12345678-1234-1234-1234-123456789abc"));
        CHECK(!PeerProtocol::IsInvalidDisplayKey("RTK2A33:0000:00004354"));
        CHECK(!PeerProtocol::IsInvalidDisplayKey("UID4354"));

        CHECK(PeerProtocol::IsInvalidRememberedDisplayOriginKey(""));
        CHECK(PeerProtocol::IsInvalidRememberedDisplayOriginKey("UID4354"));
        CHECK(PeerProtocol::IsInvalidRememberedDisplayOriginKey("#UID4354"));
        CHECK(PeerProtocol::IsInvalidRememberedDisplayOriginKey("   #UID4354"));
        CHECK(PeerProtocol::IsInvalidRememberedDisplayOriginKey("mac-host#"));
        CHECK(PeerProtocol::IsInvalidRememberedDisplayOriginKey("mac-host#00000000-0000-0000-0000-000000000000"));
        CHECK(PeerProtocol::IsInvalidRememberedDisplayOriginKey("mac-host#{00000000-0000-0000-0000-000000000000}"));
        CHECK(PeerProtocol::IsInvalidRememberedDisplayOriginKey("win-host#0000:0000:00000000"));
        CHECK(!PeerProtocol::IsInvalidRememberedDisplayOriginKey("mac-host#MAC4354"));
        CHECK(PeerProtocol::IsInvalidEndpointKey("mac-host|00000000-0000-0000-0000-000000000000"));
        CHECK(PeerProtocol::IsInvalidEndpointKey("mac-host#MAC4354"));
        CHECK(!PeerProtocol::IsInvalidEndpointKey("mac-host|MAC4354"));

        // ParsePeerLinkConfig 剥离幽灵 rememberedDisplayOrigins / displays / canonicalOrigins，保留合法项
        std::string const dirtyCfgJson = R"({
            "v": 2,
            "localHostId": "win-host",
            "rememberedDisplayOrigins": {
                "mac-host#00000000-0000-0000-0000-000000000000": {"xMm": 10, "yMm": 20, "updatedAtMs": 500},
                "win-host#0000:0000:00000000": {"xMm": 30, "yMm": 40, "updatedAtMs": 500},
                "win-host#UID4354": {"xMm": 5, "yMm": 574.4, "widthMm": 340.2, "heightMm": 599.3, "rotationDegrees": 90, "updatedAtMs": 500}
            },
            "unifiedLayout": {
                "displays": [
                    {"hostId": "mac-host", "displayKey": "00000000-0000-0000-0000-000000000000", "xMm": 0, "yMm": 0},
                    {"hostId": "win-host", "displayKey": "0000:0000:00000000", "xMm": 0, "yMm": 0},
                    {"hostId": "win-host", "displayKey": "UID4354", "xMm": 5, "yMm": 574.4, "widthMm": 340.2, "heightMm": 599.3}
                ],
                "canonicalOrigins": {
                    "mac-host#{00000000-0000-0000-0000-000000000000}": {"xMm": 1, "yMm": 2},
                    "win-host#0000:0000:00000000": {"xMm": 3, "yMm": 4},
                    "win-host#UID4354": {"xMm": 5, "yMm": 574.4}
                }
            }
        })";
        CHECK(PeerProtocol::HasInvalidDisplayKeysInPeerLinkConfigJson(dirtyCfgJson));
        auto parsedCfg = PeerProtocol::ParsePeerLinkConfig(dirtyCfgJson);
        CHECK(parsedCfg.has_value());
        if (parsedCfg)
        {
            CHECK(parsedCfg->rememberedDisplayOrigins.size() == 1u);
            CHECK(parsedCfg->rememberedDisplayOrigins.count("win-host#UID4354") == 1u);
            CHECK(parsedCfg->unifiedLayout.displays.size() == 1u);
            CHECK(parsedCfg->unifiedLayout.displays[0].displayKey == "UID4354");
            CHECK(parsedCfg->unifiedLayout.canonicalOrigins.has_value());
            CHECK(parsedCfg->unifiedLayout.canonicalOrigins->size() == 1u);
            CHECK(parsedCfg->unifiedLayout.canonicalOrigins->count("win-host#UID4354") == 1u);
            std::string const cleanJson = PeerProtocol::SerializePeerLinkConfig(*parsedCfg);
            CHECK(!PeerProtocol::HasInvalidDisplayKeysInPeerLinkConfigJson(cleanJson));
        }

        // MergeCanonicalDisplayOrigins / RecordAuthoritative / RecordInitial 拒绝幽灵键并清洗既有脏数据
        OriginMap storage;
        storage["mac-host#00000000-0000-0000-0000-000000000000"] = { 1.0, 2.0, 100 };
        storage["win-host#0000:0000:00000000"] = { 3.0, 4.0, 100 };
        OriginMap inc;
        inc["mac-host#00000000-0000-0000-0000-000000000000"] = { 9.0, 9.0, 200 };
        inc["win-host#0000:0000:00000000"] = { 9.0, 9.0, 200 };
        inc["win-host#UID4354"] = { 5.0, 574.4, 200, 340.2, 599.3, 90 };
        CHECK(PeerProtocol::MergeCanonicalDisplayOrigins(storage, inc));
        CHECK(storage.size() == 1u && storage.count("win-host#UID4354") == 1u);

        storage["mac-host#{00000000-0000-0000-0000-000000000000}"] = { 1.0, 2.0, 300 };
        PeerProtocol::UnifiedWorkspaceLayout dirtyLayout{};
        dirtyLayout.updatedAtMs = 400;
        dirtyLayout.displays = {
            Placement(kMac, "00000000-0000-0000-0000-000000000000", 0.0, 0.0, 500.0, 300.0, 0),
            Placement(kWin, "0000:0000:00000000", 0.0, 0.0, 500.0, 300.0, 0),
            Placement(kWin, "UID4352", 43.0, 0.0, 597.0, 336.0, 0),
        };
        PeerProtocol::RecordAuthoritativeDisplayConstants(storage, dirtyLayout, nullptr, 400);
        CHECK(storage.size() == 2u && storage.count("win-host#UID4354") == 1u && storage.count("win-host#UID4352") == 1u);
        std::string const serializedDirtyLayout = PeerProtocol::SerializeUnifiedWorkspaceLayout(dirtyLayout);
        CHECK(serializedDirtyLayout.find("00000000-0000-0000-0000-000000000000") == std::string::npos);
        CHECK(serializedDirtyLayout.find("0000:0000:00000000") == std::string::npos);

        storage["win-host#0000:0000:00000000"] = { 1.0, 2.0, 500 };
        PeerProtocol::RecordInitialDisplayConstantsIfMissing(storage, dirtyLayout, nullptr);
        CHECK(storage.size() == 2u && storage.count("win-host#0000:0000:00000000") == 0u);

        // ConvertHostTopologyToMmPlacements 跳过全零幽灵活跃屏
        PeerProtocol::PeerHostTopology topoWithGhost{};
        topoWithGhost.hostId = kMac;
        topoWithGhost.os = "macos";
        topoWithGhost.displays = {
            MakeDesc("00000000-0000-0000-0000-000000000000", 0, 0, 1920, 1080, 500.0, 300.0, 0, true),
            MakeDesc("MAC4354", 1920, 0, 1440, 2560, 340.2, 599.3, 90, false),
        };
        auto placements = PeerLayout::ConvertHostTopologyToMmPlacements(topoWithGhost);
        CHECK(placements.size() == 1u && placements[0].displayKey == "MAC4354");
    }

    using DisplayConvergence::DisplayModeCandidate;

    DisplayModeCandidate Mode(int w, int h, int hz, bool interlaced = false, int bpp = 32)
    {
        DisplayModeCandidate c{};
        c.pixelWidth = w;
        c.pixelHeight = h;
        c.refreshRateHz = hz;
        c.interlaced = interlaced;
        c.bitsPerPel = bpp;
        return c;
    }

    // 12. Windows strict custody: pure mode selection
    void TestSelectBestWindowsDisplayMode()
    {
        std::printf("[12] SelectBestWindowsDisplayMode: exact / Hz fallback / transpose / native fallback / rejection\n");
        using DisplayConvergence::SelectBestWindowsDisplayMode;
        std::vector<DisplayModeCandidate> const modes = {
            Mode(3840, 2160, 60), Mode(3840, 2160, 144), Mode(3840, 2160, 160),
            Mode(2560, 1440, 60), Mode(2560, 1440, 144),
            Mode(1920, 1080, 60),
            Mode(7680, 4320, 240, /*interlaced=*/true),   // rejected
            Mode(5120, 2880, 60, false, 16),              // rejected (16 bpp)
            Mode(0, 1080, 60), Mode(1920, 0, 60), Mode(1920, 1080, 0), // rejected (invalid)
        };

        // exact (W, H, Hz)
        auto r = SelectBestWindowsDisplayMode(modes, 0, 2560, 1440, 144);
        CHECK(r.has_value() && r->pixelWidth == 2560 && r->pixelHeight == 1440 && r->refreshRateHz == 144);
        CHECK(r->matchedTargetResolution && r->matchedTargetRefreshRate);

        // ±1 Hz tolerance (59 -> 60)
        r = SelectBestWindowsDisplayMode(modes, 0, 1920, 1080, 59);
        CHECK(r.has_value() && r->refreshRateHz == 60 && r->matchedTargetRefreshRate);

        // Hz unavailable on this port/cable -> highest available for the same (W, H)
        r = SelectBestWindowsDisplayMode(modes, 0, 2560, 1440, 165);
        CHECK(r.has_value() && r->pixelWidth == 2560 && r->refreshRateHz == 144);
        CHECK(r->matchedTargetResolution && !r->matchedTargetRefreshRate);

        // no Hz target -> highest available
        r = SelectBestWindowsDisplayMode(modes, 0, 3840, 2160, 0);
        CHECK(r.has_value() && r->refreshRateHz == 160 && !r->matchedTargetRefreshRate && r->matchedTargetResolution);

        // auto transpose under 90 / 270: the target (3840, 2160) becomes (2160, 3840); candidates are orientation-agnostic
        r = SelectBestWindowsDisplayMode(modes, 90, 3840, 2160, 160);
        CHECK(r.has_value() && r->pixelWidth == 2160 && r->pixelHeight == 3840 && r->refreshRateHz == 160);
        r = SelectBestWindowsDisplayMode(modes, 270, 1440, 2560, 144);
        CHECK(r.has_value() && r->pixelWidth == 1440 && r->pixelHeight == 2560 && r->refreshRateHz == 144);
        // landscape rotation re-aligns a portrait-reported target
        r = SelectBestWindowsDisplayMode(modes, 180, 2160, 3840, 60);
        CHECK(r.has_value() && r->pixelWidth == 3840 && r->pixelHeight == 2160 && r->refreshRateHz == 60);
        // candidates enumerated in portrait are matched too
        std::vector<DisplayModeCandidate> const portraitEnum = { Mode(2160, 3840, 120), Mode(1080, 1920, 60) };
        r = SelectBestWindowsDisplayMode(portraitEnum, 0, 3840, 2160, 120);
        CHECK(r.has_value() && r->pixelWidth == 3840 && r->pixelHeight == 2160 && r->refreshRateHz == 120);

        // dual-mode monitor switched: (W, H) vanished -> native / highest area + highest Hz, in target orientation
        r = SelectBestWindowsDisplayMode(modes, 0, 5120, 1440, 120);
        CHECK(r.has_value() && r->pixelWidth == 3840 && r->pixelHeight == 2160 && r->refreshRateHz == 160);
        CHECK(!r->matchedTargetResolution && !r->matchedTargetRefreshRate);
        r = SelectBestWindowsDisplayMode(modes, 90, 5120, 1440, 120);
        CHECK(r.has_value() && r->pixelWidth == 2160 && r->pixelHeight == 3840 && r->refreshRateHz == 160);
        // missing target resolution also falls back to native
        r = SelectBestWindowsDisplayMode(modes, 0, 0, 0, 0);
        CHECK(r.has_value() && r->pixelWidth == 3840 && r->refreshRateHz == 160);

        // interlaced / < 32 bpp / invalid only -> nullopt
        std::vector<DisplayModeCandidate> const onlyBad = {
            Mode(1920, 1080, 60, true), Mode(1920, 1080, 60, false, 24), Mode(0, 0, 0)
        };
        CHECK(!SelectBestWindowsDisplayMode(onlyBad, 0, 1920, 1080, 60).has_value());
        CHECK(!SelectBestWindowsDisplayMode({}, 0, 1920, 1080, 60).has_value());
        // interlaced duplicate of the target must not be chosen even if it has a better Hz
        std::vector<DisplayModeCandidate> const mixed = { Mode(1920, 1080, 60), Mode(1920, 1080, 120, true) };
        r = SelectBestWindowsDisplayMode(mixed, 0, 1920, 1080, 120);
        CHECK(r.has_value() && r->refreshRateHz == 60 && !r->matchedTargetRefreshRate);
    }

    // 13. Windows strict custody: curated mode list
    void TestCurateDisplayModeOptions()
    {
        std::printf("[13] CurateDisplayModeOptions: cap <= 24, active kept, descending rates, deterministic ids\n");
        using DisplayConvergence::CurateDisplayModeOptions;
        std::vector<DisplayModeCandidate> const modes = {
            Mode(1920, 1080, 60), Mode(1920, 1080, 144), Mode(1920, 1080, 60), // duplicate rate
            Mode(3840, 2160, 60), Mode(3840, 2160, 160), Mode(3840, 2160, 120),
            Mode(2560, 1440, 144), Mode(2560, 1440, 60),
            Mode(1280, 720, 60, true),            // interlaced -> dropped
            Mode(1024, 768, 60, false, 16),       // 16 bpp -> dropped
        };
        auto const out = CurateDisplayModeOptions(modes, 2560, 1440, 144);
        CHECK(out.size() == 3u);
        CHECK(out[0].w == 3840u && out[1].w == 2560u && out[2].w == 1920u); // area desc
        CHECK((out[0].rates == std::vector<uint16_t>{ 160, 120, 60 }));
        CHECK((out[2].rates == std::vector<uint16_t>{ 144, 60 }));
        CHECK(!out[0].active && out[1].active && !out[2].active);
        CHECK(out[1].pxW == 2560u && out[1].pxH == 1440u && !out[1].hidpi);
        CHECK(out[1].id == (((2560u & 0x7FFFu) << 16) | ((1440u & 0x7FFFu) << 1)));
        CHECK(out[0].id != out[1].id && out[1].id != out[2].id);
        // deterministic regardless of input order
        std::vector<DisplayModeCandidate> reversed(modes.rbegin(), modes.rend());
        CHECK(CurateDisplayModeOptions(reversed, 2560, 1440, 144) == out);

        // cap <= 24 and active mode (smallest area) preserved
        std::vector<DisplayModeCandidate> many;
        for (int i = 0; i < 60; ++i)
        {
            for (int hz = 30; hz < 70; ++hz) many.push_back(Mode(3840 - i * 32, 2160 - i * 18, hz));
        }
        auto const capped = CurateDisplayModeOptions(many, 3840 - 59 * 32, 2160 - 59 * 18, 45);
        CHECK(capped.size() == 24u);
        bool activeKept = false;
        size_t activeCount = 0;
        for (auto const& m : capped)
        {
            CHECK(m.rates.size() <= 16u);
            for (size_t i = 1; i < m.rates.size(); ++i) CHECK(m.rates[i - 1] > m.rates[i]);
            if (m.active)
            {
                ++activeCount;
                activeKept = (m.w == static_cast<uint32_t>(3840 - 59 * 32));
                CHECK(std::find(m.rates.begin(), m.rates.end(), 45) != m.rates.end()); // current Hz survives the 16-rate cap
            }
        }
        CHECK(activeKept && activeCount == 1u);
        CHECK(capped.front().w == 3840u);

        // current mode missing from enumeration is still surfaced
        auto const synthetic = CurateDisplayModeOptions({ Mode(1920, 1080, 60) }, 1366, 768, 75);
        CHECK(synthetic.size() == 2u);
        CHECK(synthetic[1].active && synthetic[1].w == 1366u && synthetic[1].rates.size() == 1u && synthetic[1].rates[0] == 75u);
        // explicit small caps
        auto const tiny = CurateDisplayModeOptions(modes, 1920, 1080, 60, 2, 1);
        CHECK(tiny.size() == 2u);
        CHECK(tiny[1].active && tiny[1].w == 1920u && tiny[1].rates.size() == 1u);
        CHECK(CurateDisplayModeOptions({}, 0, 0, 0).empty());
    }

    // 14. Windows strict custody: canonical mode + rotation mismatches (single display included)
    void TestCanonicalModeAndRotationMismatches()
    {
        std::printf("[14] ComputeCanonicalModeAndRotationMismatches: single display, Hz drop, rotation, in-sync\n");
        using DisplayConvergence::ComputeCanonicalModeAndRotationMismatches;
        auto makeTopo = [](int rot, int pw, int ph, int hz) {
            PeerProtocol::PeerHostTopology t{};
            t.hostId = kWin;
            auto d = MakeDesc("UID4352", 0, 0, static_cast<double>(pw), static_cast<double>(ph), 597.0, 336.0, rot, true);
            d.pixelWidth = pw;
            d.pixelHeight = ph;
            d.refreshRateHz = hz;
            t.displays = { d };
            t.activeDisplayCount = 1;
            return t;
        };
        OriginMap canon;
        UnifiedDisplayOriginMm o{ 0.0, 0.0, 100, 597.0, 336.0, 0 };
        o.pixelWidth = 3840;
        o.pixelHeight = 2160;
        o.refreshRateHz = 160;
        canon[MakeRememberedDisplayOriginKey(kWin, "UID4352")] = o;

        // in sync
        CHECK(ComputeCanonicalModeAndRotationMismatches(kWin, makeTopo(0, 3840, 2160, 160), canon).empty());
        // +-1 Hz noise (59.94 style rounding) is not a mismatch
        CHECK(ComputeCanonicalModeAndRotationMismatches(kWin, makeTopo(0, 3840, 2160, 159), canon).empty());

        // Hz drop 160 -> 60 on a single display
        auto hz = ComputeCanonicalModeAndRotationMismatches(kWin, makeTopo(0, 3840, 2160, 60), canon);
        CHECK(hz.size() == 1u && hz[0].refreshRateDiffers && !hz[0].rotationDiffers && !hz[0].modeDiffers);
        CHECK(hz[0].displayKey == "UID4352" && hz[0].targetRefreshRateHz == 160);
        CHECK(hz[0].targetRotationDegrees == 0 && hz[0].targetPixelWidth == 3840 && hz[0].targetPixelHeight == 2160);

        // resolution drop
        auto res = ComputeCanonicalModeAndRotationMismatches(kWin, makeTopo(0, 1920, 1080, 160), canon);
        CHECK(res.size() == 1u && res[0].modeDiffers && !res[0].refreshRateDiffers);
        CHECK(res[0].targetPixelWidth == 3840 && res[0].targetPixelHeight == 2160);

        // rotation mismatch: canonical expects 90, OS is at 0 (landscape 3840x2160) -> target is oriented 2160x3840
        canon[MakeRememberedDisplayOriginKey(kWin, "UID4352")].rotationDegrees = 90;
        auto rot = ComputeCanonicalModeAndRotationMismatches(kWin, makeTopo(0, 3840, 2160, 160), canon);
        CHECK(rot.size() == 1u && rot[0].rotationDiffers && rot[0].targetRotationDegrees == 90);
        CHECK(rot[0].targetPixelWidth == 2160 && rot[0].targetPixelHeight == 3840);
        CHECK(!rot[0].modeDiffers && !rot[0].refreshRateDiffers); // same mode, only parity differs
        // already rotated and in sync
        CHECK(ComputeCanonicalModeAndRotationMismatches(kWin, makeTopo(90, 2160, 3840, 160), canon).empty());
        // everything differs at once
        auto all = ComputeCanonicalModeAndRotationMismatches(kWin, makeTopo(270, 1440, 2560, 60), canon);
        CHECK(all.size() == 1u && all[0].rotationDiffers && all[0].modeDiffers && all[0].refreshRateDiffers);
        CHECK(all[0].targetRotationDegrees == 90 && all[0].targetPixelWidth == 2160 && all[0].targetRefreshRateHz == 160);

        // no canonical record / inactive display / legacy record without Layer-2 -> nothing to enforce
        CHECK(ComputeCanonicalModeAndRotationMismatches(kWin, makeTopo(0, 3840, 2160, 160), OriginMap{}).empty());
        auto inactive = makeTopo(0, 1920, 1080, 30);
        inactive.displays[0].isActive = false;
        CHECK(ComputeCanonicalModeAndRotationMismatches(kWin, inactive, canon).empty());
        OriginMap legacy;
        legacy[MakeRememberedDisplayOriginKey(kWin, "UID4352")] = { 0.0, 0.0, 100, 597.0, 336.0, 0 };
        CHECK(ComputeCanonicalModeAndRotationMismatches(kWin, makeTopo(0, 1920, 1080, 30), legacy).empty());
        // case-insensitive key lookup
        OriginMap lower;
        lower[MakeRememberedDisplayOriginKey(kWin, "uid4352")] = o;
        CHECK(ComputeCanonicalModeAndRotationMismatches(kWin, makeTopo(0, 3840, 2160, 60), lower).size() == 1u);
    }

    // 15. Windows strict custody: SystemDisplay mode APIs keep their non-Win32 stub shape; stationary Hz edit persists
    void TestSystemDisplayModeStubsAndStationaryRefreshRateEdit()
    {
        std::printf("[15] SystemDisplay mode stubs + stationary refresh-rate edit with modeHints\n");
        CHECK(SystemDisplay::EnumerateDisplayModes(L"\\\\.\\DISPLAY1").empty());
        CHECK(SystemDisplay::ApplyDisplayModeAndRotation(L"\\\\.\\DISPLAY1", L"STUBKEY-MODE", 270, 3840, 2160, 144, true));
        auto known = SystemDisplay::CcdSoftDisconnectManager::Instance().GetKnownDisplayRotation(L"STUBKEY-MODE");
        CHECK(known.has_value() && *known == 270);

        auto topo = MakeTopology(kWin, kWin);
        OriginMap origins;
        UnifiedDisplayOriginMm o{ 43.0, 0.0, 100, 597.0, 336.0, 0 };
        o.pixelWidth = 3840;
        o.pixelHeight = 2160;
        o.refreshRateHz = 60;
        std::string const landKey = MakeRememberedDisplayOriginKey(kWin, "UID4352");
        origins[landKey] = o;
        PeerProtocol::UnifiedWorkspaceLayout layout{};
        layout.updatedAtMs = 200;
        layout.displays = { Placement(kWin, "UID4352", 43.0, 0.0, 597.0, 336.0, 0) };
        std::vector<PeerProtocol::UnifiedDisplayPlacement> observed = layout.displays;
        std::unordered_map<std::string, PeerProtocol::DisplayModeCustody> hints;
        PeerProtocol::DisplayModeCustody mode{};
        mode.pixelWidth = 3840;
        mode.pixelHeight = 2160;
        mode.refreshRateHz = 144; // user raised 60 Hz -> 144 Hz in Windows Settings while stationary
        hints[landKey] = mode;
        auto res = DisplayConvergence::ApplyStationaryOsChangeWithSandwichGuard(
            origins, kWin, observed, layout, &topo, 7000, &hints);
        CHECK(res.changed);
        CHECK(origins.at(landKey).refreshRateHz == 144 && origins.at(landKey).updatedAtMs == 7000);
        CHECK(origins.at(landKey).pixelWidth == 3840);
        // without hints the custodied Hz is preserved (never silently reset)
        OriginMap kept = origins;
        auto res2 = DisplayConvergence::ApplyStationaryOsChangeWithSandwichGuard(kept, kWin, observed, layout, &topo, 8000);
        (void)res2;
        CHECK(kept.at(landKey).refreshRateHz == 144);
    }

} // namespace

int main()
{
    TestWireRotationAndCanonicalOrigins();
    TestAuthoritativeVsInitialIsolation();
    TestMergeCanonicalLww();
    TestThreeScreenPermutationZeroDrift();
    TestTransientRotationRoundTripNoAccumulatedDrift();
    TestStructuralWriteGate();
    TestStationaryEditAndSandwich();
    TestPlaceholderSwitchBackAndHpdGhost();
    TestKnownRotationCacheAndApiCompat();
    TestCalibrationAuthoritativeSyncUpdatesInactiveSibling();
    TestRealWorldRatchetRegressionBothLocalAndPeer();
    TestSizelessLegacySiblingDoesNotPolluteOwnOrigin();
    TestGhostDisplayKeySanitization();
    TestSelectBestWindowsDisplayMode();
    TestCurateDisplayModeOptions();
    TestCanonicalModeAndRotationMismatches();
    TestSystemDisplayModeStubsAndStationaryRefreshRateEdit();
    std::printf("DisplayConstantsConvergenceTests: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
