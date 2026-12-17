#include "OffHostDisconnect.h"
#include "PortHostSync.h"
#include "ScreenIpBinding.h"
#include "SystemDisplay.h"

#include <cstdint>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
    void Expect(bool condition, std::string const& message = "assertion failed")
    {
        if (!condition)
        {
            throw std::runtime_error(message);
        }
    }

    template <typename T>
    void ExpectEqual(T const& actual, T const& expected, std::string const& message = {})
    {
        if (!(actual == expected))
        {
            std::ostringstream oss;
            if (!message.empty())
            {
                oss << message << ": ";
            }
            oss << "value mismatch";
            throw std::runtime_error(oss.str());
        }
    }

    SystemDisplay::DisplayInfo MakeDisplay(
        std::wstring stableKey,
        std::wstring gdiName,
        bool isBuiltin,
        bool isPrimary,
        int width = 3840,
        int height = 2160,
        int rotation = 0)
    {
        SystemDisplay::DisplayInfo d;
        d.stableKey = std::move(stableKey);
        d.gdiDeviceName = std::move(gdiName);
        d.friendlyName = isBuiltin ? L"Laptop" : L"Redmi G Pro 27U";
        d.isBuiltin = isBuiltin;
        d.isPrimary = isPrimary;
        d.isSmartMonitor = !isBuiltin;
        d.pixelWidth = width;
        d.pixelHeight = height;
        d.refreshRateHz = 160;
        d.rotationDegrees = rotation;
        d.bounds = { 0, 0, width, height };
        d.workArea = d.bounds;
        return d;
    }
} // namespace

int main()
{
    int total = 0;
    int failed = 0;

    auto check = [&](std::string const& name, auto&& body) {
        ++total;
        try
        {
            body();
            std::cout << "  ✓ " << name << "\n";
        }
        catch (std::exception const& ex)
        {
            ++failed;
            std::cerr << "  ✗ " << name << ": " << ex.what() << "\n";
        }
    };

    std::cout << "OffHostDisconnect Policy & State Machine:\n";

    // ========================================================================
    // 1. Ownership & Action Planning (Fail-open, 900ms debounce, 0ms reconnect)
    // ========================================================================
    check("Ownership & Fail-Open：未知本机端口、非法输入源或离线时绝不误断屏", [] {
        using namespace OffHostDisconnect;

        auto laptop = MakeDisplay(L"BUILTIN_EDP", L"\\\\.\\DISPLAY0", true, true, 2560, 1600);
        auto ext = MakeDisplay(L"\\\\?\\DISPLAY#XMI27B3#5&1111#{guid}", L"\\\\.\\DISPLAY1", false, false);
        std::vector<SystemDisplay::DisplayInfo> displays = { laptop, ext };

        Coordinator coord;

        // 1) lockedLocalPort 未知 -> Unknown -> 绝不断开
        MonitorEvaluationInput mUnknownPort;
        mUnknownPort.monitorId = "mon-1";
        mUnknownPort.isOnline = true;
        mUnknownPort.hasPhysicalDisplay = true;
        mUnknownPort.physicalDisplayKey = ext.stableKey;
        mUnknownPort.currentSource = 29; // DP
        Expect(ClassifyOwnership(mUnknownPort) == HostOwnership::Unknown, "无本机端口应为 Unknown");
        Expect(coord.Evaluate(1000, true, displays, { mUnknownPort }).empty(), "t=1000 不应动作");
        Expect(coord.Evaluate(3000, true, displays, { mUnknownPort }).empty(), "t=3000 仍不应断开");
        Expect(!coord.NextWakeupDelayMs(3000).has_value(), "Fail-open 不应挂防抖定时器");

        // 2) currentSource 非法 (-1 / 99) -> Unknown -> 绝不断开
        MonitorEvaluationInput mBadSource = mUnknownPort;
        mBadSource.lockedLocalPort = 23; // HDMI 1
        mBadSource.currentSource = -1;
        Expect(ClassifyOwnership(mBadSource) == HostOwnership::Unknown, "非法源 -1 应为 Unknown");
        Expect(coord.Evaluate(4000, true, displays, { mBadSource }).empty(), "非法源不应动作");
        Expect(coord.Evaluate(6000, true, displays, { mBadSource }).empty(), "非法源超时后仍不应断开");

        // 3) 离线 (!isOnline) -> 即使缓存的 currentSource != lockedLocalPort 也绝不发起新软断开
        MonitorEvaluationInput mOffline = mBadSource;
        mOffline.isOnline = false;
        mOffline.currentSource = 29;
        Expect(coord.Evaluate(7000, true, displays, { mOffline }).empty(), "离线不应发起软断开");
        Expect(coord.Evaluate(9000, true, displays, { mOffline }).empty(), "离线超时后仍不应发起软断开");
    });

    check("900ms 防抖断开与 0ms 即时重连（含 OSD 轮切中途取消 + pendingLocalSwitchTarget 乐观重连）", [] {
        using namespace OffHostDisconnect;

        auto laptop = MakeDisplay(L"BUILTIN_EDP", L"\\\\.\\DISPLAY0", true, true, 2560, 1600);
        auto ext = MakeDisplay(L"\\\\?\\DISPLAY#XMI27B3#5&AAAA#{guid}", L"\\\\.\\DISPLAY1", false, false);

        Coordinator coord;
        MonitorEvaluationInput mon;
        mon.monitorId = "mon-main";
        mon.isOnline = true;
        mon.hasPhysicalDisplay = true;
        mon.physicalDisplayKey = ext.stableKey;
        mon.lockedLocalPort = 23; // Windows = HDMI 1 (23)
        mon.currentSource = 29;   // Switched to Mac = DP (29)

        // t=1000ms: 刚切至异机 -> 进入 900ms 防抖，尚不断开
        auto a0 = coord.Evaluate(1000, true, { laptop, ext }, { mon });
        Expect(a0.empty(), "t=1000ms 防抖期内不得立即断开");
        ExpectEqual(coord.NextWakeupDelayMs(1000), std::optional<uint64_t>(900), "应预约 900ms 防抖唤醒");

        // t=1500ms: 用户在 OSD 轮切经过异机后又切回本机 23 -> 防抖立即取消
        mon.currentSource = 23;
        Expect(coord.Evaluate(1500, true, { laptop, ext }, { mon }).empty(), "切回本机取消防抖");
        Expect(!coord.NextWakeupDelayMs(1500).has_value(), "防抖取消后不应残留定时器");

        // t=2000ms: 再次切至异机 29；t=2899ms (899ms) 仍未到期；t=2900ms (900ms) 精确触发 Disconnect
        mon.currentSource = 29;
        Expect(coord.Evaluate(2000, true, { laptop, ext }, { mon }).empty(), "t=2000ms 重新计时");
        ExpectEqual(coord.NextWakeupDelayMs(2899), std::optional<uint64_t>(1), "t=2899ms 剩 1ms");
        Expect(coord.Evaluate(2899, true, { laptop, ext }, { mon }).empty(), "899ms 仍不得提前断开");

        auto aDisc = coord.Evaluate(2900, true, { laptop, ext }, { mon });
        ExpectEqual(aDisc.size(), size_t(1), "900ms 到期应产出 1 条 Disconnect");
        Expect(aDisc[0].kind == ActionKind::Disconnect, "动作类型应为 Disconnect");
        ExpectEqual(aDisc[0].monitorId, std::string("mon-main"));
        ExpectEqual(aDisc[0].displayKey, ext.stableKey);
        ExpectEqual(aDisc[0].localPort, std::optional<int>(23));

        // 模拟软断开成功：屏幕从活跃列表移除，仅剩内置屏，钉住 pinnedDisplayKey 与 pinnedLocalPort
        coord.NotifyDisconnectSucceeded("mon-main");
        mon.isAutoSoftDisconnected = true;
        mon.hasPhysicalDisplay = false;
        mon.physicalDisplayKey.clear();
        mon.pinnedDisplayKey = ext.stableKey;
        mon.pinnedLocalPort = 23;
        mon.lockedLocalPort.reset(); // 即使 lockedLocalPort 为空，pinnedLocalPort 仍保证归属可判定

        // 场景 A：本机按下热键发起切回 (pendingLocalSwitchTarget = 23)，尽管 currentSource 仍为 29，必须 0ms 立即重连！
        mon.pendingLocalSwitchTarget = 23;
        auto aLocalRec = coord.Evaluate(3200, true, { laptop }, { mon });
        ExpectEqual(aLocalRec.size(), size_t(1), "pendingLocalSwitchTarget 命中 pinnedLocalPort 应 0ms 立即重连");
        Expect(aLocalRec[0].kind == ActionKind::Reconnect, "动作应为 Reconnect");
        Expect(aLocalRec[0].reconnectReason == ReconnectReason::ReturnedToLocalHost, "原因为切回本机");

        // 场景 B：模拟首次 SoftReconnect 因显示器切源 HPD 低脉冲失败，验证 +600ms / +1400ms / +2600ms 阶梯重试
        ExpectEqual(coord.NextWakeupDelayMs(3200), std::optional<uint64_t>(600), "首次重连未成应调度 +600ms 重试");
        Expect(coord.Evaluate(3799, true, { laptop }, { mon }).empty(), "+599ms 不早发");
        ExpectEqual(coord.Evaluate(3800, true, { laptop }, { mon }).size(), size_t(1), "+600ms 第 1 次 HPD 重试");
        ExpectEqual(coord.NextWakeupDelayMs(3800), std::optional<uint64_t>(800), "下次重试应在 +1400ms (剩 800ms)");
        ExpectEqual(coord.Evaluate(4600, true, { laptop }, { mon }).size(), size_t(1), "+1400ms 第 2 次 HPD 重试");
        ExpectEqual(coord.Evaluate(5800, true, { laptop }, { mon }).size(), size_t(1), "+2600ms 第 3 次 HPD 重试");

        coord.NotifyReconnectSucceeded("mon-main");
        Expect(!coord.NextWakeupDelayMs(5800).has_value(), "重连成功后清理所有重试定时器");

        // 场景 C：再次处于软断开态，对端 Mac 通过 BLE STATE 推送 currentSource = 23 -> 0ms 立即重连
        mon.pendingLocalSwitchTarget.reset();
        mon.currentSource = 23;
        auto aRemoteRec = coord.Evaluate(7000, true, { laptop }, { mon });
        ExpectEqual(aRemoteRec.size(), size_t(1), "远端切回 currentSource == pinnedLocalPort 应 0ms 立即重连");
        Expect(aRemoteRec[0].kind == ActionKind::Reconnect);
        Expect(aRemoteRec[0].reconnectReason == ReconnectReason::ReturnedToLocalHost);
    });

    // ========================================================================
    // 2. Simultaneous Monitor Swap (Monitor A Mac->Win + Monitor B Win->Mac)
    // ========================================================================
    check("双屏同时对调（合盖无内屏：A 从 Mac 切回 Win + B 从 Win 切去 Mac）：A 先 0ms 重连，B 等 A 真正激活后才断开，全程屏幕数 >= 1", [] {
        using namespace OffHostDisconnect;

        auto dispA = MakeDisplay(L"\\\\?\\DISPLAY#XMI27B3#5&1111#{guid}", L"\\\\.\\DISPLAY1", false, true);
        auto dispB = MakeDisplay(L"\\\\?\\DISPLAY#XMI27B3#5&2222#{guid}", L"\\\\.\\DISPLAY2", false, false, 2160, 3840, 90);

        // 初始态：笔记本合盖（无内置屏），显示器 A 已软断开（此前在 Mac DP=29），显示器 B 当前在 Windows（HDMI1=23）为唯一活跃屏
        MonitorEvaluationInput monA;
        monA.monitorId = "mon-A";
        monA.isOnline = true;
        monA.isAutoSoftDisconnected = true;
        monA.pinnedDisplayKey = dispA.stableKey;
        monA.pinnedLocalPort = 23;
        monA.currentSource = 29;

        MonitorEvaluationInput monB;
        monB.monitorId = "mon-B";
        monB.isOnline = true;
        monB.hasPhysicalDisplay = true;
        monB.physicalDisplayKey = dispB.stableKey;
        monB.lockedLocalPort = 23;
        monB.currentSource = 23;

        Coordinator coord;

        // t=1000ms: 用户一键对调！A 切回 Windows (23)，B 切去 Mac (29)
        monA.currentSource = 23;
        monB.currentSource = 29;

        auto step1 = coord.Evaluate(1000, true, { dispB }, { monA, monB });
        ExpectEqual(step1.size(), size_t(1), "对调瞬间只应立即重连 A，绝不可同时断开 B");
        Expect(step1[0].kind == ActionKind::Reconnect && step1[0].monitorId == "mon-A", "A 必须 0ms 立即重连");

        // 假设显示器 A 的硬件 HPD 握手较慢，到 t=1900ms（B 的 900ms 防抖已到期）时 A 尚未完成重连进入 activeDisplays！
        // 此时 activeDisplays 仍只有 [dispB]：B 必须被 Headless 守卫拦截等待，确保活跃屏幕数绝不跌至 0！
        auto step2 = coord.Evaluate(1900, true, { dispB }, { monA, monB });
        for (auto const& act : step2)
        {
            Expect(act.kind != ActionKind::Disconnect, "A 尚未重新激活前，B 严禁抢先断开导致 0 屏真空");
        }

        // t=2400ms: 显示器 A 完成 HPD 重连并正式出现在 activeDisplays = [dispA, dispB]（此时活跃屏 = 2）
        coord.NotifyReconnectSucceeded("mon-A");
        monA.isAutoSoftDisconnected = false;
        monA.hasPhysicalDisplay = true;
        monA.physicalDisplayKey = dispA.stableKey;
        monA.lockedLocalPort = 23;
        monA.pinnedDisplayKey.clear();
        monA.pinnedLocalPort.reset();

        auto step3 = coord.Evaluate(2400, true, { dispA, dispB }, { monA, monB });
        ExpectEqual(step3.size(), size_t(1), "A 已激活在线后，早已满 900ms 防抖的 B 应立即平滑断开");
        Expect(step3[0].kind == ActionKind::Disconnect && step3[0].monitorId == "mon-B", "现在安全断开 B");

        // 同批既有 Reconnect 又有已满防抖 Disconnect 时（含第 3 块内置屏）：Reconnect 永远排在 Disconnect 之前
        auto laptop = MakeDisplay(L"BUILTIN", L"\\\\.\\DISPLAY0", true, true, 2560, 1600);
        Coordinator batchCoord;
        MonitorEvaluationInput bMonA = monA;
        bMonA.isAutoSoftDisconnected = true;
        bMonA.hasPhysicalDisplay = false;
        bMonA.pinnedDisplayKey = dispA.stableKey;
        bMonA.pinnedLocalPort = 23;
        bMonA.currentSource = 29;

        MonitorEvaluationInput bMonB = monB;
        bMonB.currentSource = 29;
        Expect(batchCoord.Evaluate(100, true, { laptop, dispB }, { bMonA, bMonB }).empty(), "B 启动 900ms 防抖");
        bMonA.currentSource = 23; // t=1000ms 时 A 需重连、B 防抖刚好到期需断开
        auto batchActions = batchCoord.Evaluate(1000, true, { laptop, dispB }, { bMonA, bMonB });
        ExpectEqual(batchActions.size(), size_t(2), "同批应产生 1 条 Reconnect + 1 条 Disconnect");
        Expect(batchActions[0].kind == ActionKind::Reconnect && batchActions[0].monitorId == "mon-A", "Reconnect 必须排第 1");
        Expect(batchActions[1].kind == ActionKind::Disconnect && batchActions[1].monitorId == "mon-B", "Disconnect 必须排第 2");
    });

    // ========================================================================
    // 3. Headless Guard, 15s Offline Safety Escape Hatch & Lease Preservation
    // ========================================================================
    check("Headless 守卫（合盖单屏 / 合盖双外接同时切往异机）与 15s 离线安全逃生阀", [] {
        using namespace OffHostDisconnect;

        auto disp1 = MakeDisplay(L"\\\\?\\DISPLAY#XMI27B3#5&1111#{guid}", L"\\\\.\\DISPLAY1", false, true);
        auto disp2 = MakeDisplay(L"\\\\?\\DISPLAY#XMI27B3#5&2222#{guid}", L"\\\\.\\DISPLAY2", false, false);
        auto laptop = MakeDisplay(L"BUILTIN_EDP", L"\\\\.\\DISPLAY0", true, false, 2560, 1600);

        // 1) 合盖仅剩最后一块可见外接屏切往 Mac -> 拒绝断开，且防抖到期后停止定时器轮询（0% CPU 空转）
        Coordinator singleCoord;
        MonitorEvaluationInput m1;
        m1.monitorId = "m1";
        m1.isOnline = true;
        m1.hasPhysicalDisplay = true;
        m1.physicalDisplayKey = disp1.stableKey;
        m1.lockedLocalPort = 23;
        m1.currentSource = 29;

        Expect(singleCoord.Evaluate(1000, true, { disp1 }, { m1 }).empty(), "t=1000 启动防抖");
        Expect(singleCoord.Evaluate(1900, true, { disp1 }, { m1 }).empty(), "t=1900 唯一屏幕绝不可断开");
        Expect(!singleCoord.NextWakeupDelayMs(1900).has_value(), "受 Headless 守卫阻塞期间不挂空转定时器");

        // 一旦打开笔记本屏幕（新增可见屏 laptop），无需再等 900ms 即可断开异机屏 m1
        auto afterLidOpen = singleCoord.Evaluate(5000, true, { laptop, disp1 }, { m1 });
        ExpectEqual(afterLidOpen.size(), size_t(1), "开盖出现内置屏后允许断开异机外接屏");
        Expect(afterLidOpen[0].kind == ActionKind::Disconnect);

        // 2) 合盖双外接屏同时切往 Mac（软 KVM 同步切源）-> 两块都是 OnOtherHost，拒绝全部断开避免掉到 0 屏
        Coordinator dualAwayCoord;
        MonitorEvaluationInput m2 = m1;
        m2.monitorId = "m2";
        m2.physicalDisplayKey = disp2.stableKey;

        Expect(dualAwayCoord.Evaluate(1000, true, { disp1, disp2 }, { m1, m2 }).empty(), "t=1000");
        Expect(dualAwayCoord.Evaluate(2500, true, { disp1, disp2 }, { m1, m2 }).empty(), "双外接同时在异机且无第 3 屏时不得断开至 0 屏");

        // 3) 15s 离线安全重连逃生阀：已软断开的屏幕连续离线满 15000ms 自动恢复重连
        Coordinator offlineCoord;
        MonitorEvaluationInput mDisc;
        mDisc.monitorId = "m-disc";
        mDisc.isOnline = false;
        mDisc.isAutoSoftDisconnected = true;
        mDisc.pinnedDisplayKey = disp1.stableKey;
        mDisc.pinnedLocalPort = 23;
        mDisc.currentSource = 29;

        Expect(offlineCoord.Evaluate(10000, true, { laptop }, { mDisc }).empty(), "刚离线 0ms 不重连");
        ExpectEqual(offlineCoord.NextWakeupDelayMs(10000), std::optional<uint64_t>(15000), "应预约 15s 逃生阀唤醒");
        Expect(offlineCoord.Evaluate(24999, true, { laptop }, { mDisc }).empty(), "离线 14.999s 尚未触发");

        auto escaped = offlineCoord.Evaluate(25000, true, { laptop }, { mDisc });
        ExpectEqual(escaped.size(), size_t(1), "连续离线满 15s 必须触发逃生阀重连");
        Expect(escaped[0].kind == ActionKind::Reconnect);
        Expect(escaped[0].reconnectReason == ReconnectReason::OfflineSafetyTimeout);
    });

    check("软断开期间真拔线 4s 宽限期、PortHost 租约粘性保留（绝不误发 Clear 0）与未绑定配置防串绑", [] {
        using namespace OffHostDisconnect;

        auto laptop = MakeDisplay(L"BUILTIN_EDP", L"\\\\.\\DISPLAY0", true, true, 2560, 1600);
        auto extA = MakeDisplay(L"\\\\?\\DISPLAY#XMI27B3#5&1111#{guid}", L"\\\\.\\DISPLAY1", false, false);
        auto extB = MakeDisplay(L"\\\\?\\DISPLAY#XMI27B3#5&2222#{guid}", L"\\\\.\\DISPLAY2", false, false);

        // 1) 软断开期间 HPD 短暂脉冲 targetPhysicallyAvailable=false (< 4s) 不误判为拔线；持续 >= 4s 触发 DropPhysicalUnplug
        Coordinator coord;
        MonitorEvaluationInput mon;
        mon.monitorId = "mon-a";
        mon.isOnline = true;
        mon.isAutoSoftDisconnected = true;
        mon.pinnedDisplayKey = extA.stableKey;
        mon.pinnedLocalPort = 23;
        mon.currentSource = 29;
        mon.targetPhysicallyAvailable = false;

        Expect(coord.Evaluate(1000, true, { laptop }, { mon }).empty(), "t=1000 拔线宽限期起点");
        ExpectEqual(coord.NextWakeupDelayMs(1000), std::optional<uint64_t>(4000), "预约 4s 拔线宽限检查");
        Expect(coord.Evaluate(3000, true, { laptop }, { mon }).empty(), "2s 短暂 HPD 低脉冲不得误丢弃租约");

        // HPD 恢复 -> 重置拔线计时
        mon.targetPhysicallyAvailable = true;
        Expect(coord.Evaluate(3200, true, { laptop }, { mon }).empty(), "HPD 恢复重置拔线计时");
        Expect(!coord.NextWakeupDelayMs(3200).has_value(), "在线稳定软断开态无多余唤醒定时器");

        // 真正物理拔线满 4000ms -> DropPhysicalUnplug
        mon.targetPhysicallyAvailable = false;
        Expect(coord.Evaluate(4000, true, { laptop }, { mon }).empty(), "t=4000 重新计时");
        auto unplugAct = coord.Evaluate(8000, true, { laptop }, { mon });
        ExpectEqual(unplugAct.size(), size_t(1), "真拔线满 4s 应触发 DropPhysicalUnplug");
        Expect(unplugAct[0].kind == ActionKind::DropPhysicalUnplug);

        // 2) 验证软断开期间传入 pinnedTransportFamily + pinnedLocalPort 给 PortHostAttributionEngine 绝不会发出 Clear(0)
        PortHostSync::PortHostAttributionEngine::Input leaseIn;
        leaseIn.localOs = BleProtocol::ConnectedHostOS::Win;
        leaseIn.localHostId = "A1B2C3D4";
        leaseIn.localPhysicalLink = SystemDisplay::DisplayTransportFamily::Hdmi; // pinnedTransportFamily
        leaseIn.currentSource = 29; // Mac 正在用 DP
        leaseIn.pluggedPorts = std::vector<int>{ 23, 29 }; // 软断开期间钉住 23 在 plugged 集合内
        leaseIn.previousLockedLocalPort = 23; // pinnedLocalPort
        leaseIn.previouslyPublishedLease = true;
        auto keepDecision = PortHostSync::PortHostAttributionEngine::Evaluate(leaseIn);
        Expect(keepDecision.action == PortHostSync::PortHostAttributionEngine::ActionKind::Claim, "软断开期间必须继续续租 Claim 而非 Clear");
        ExpectEqual(keepDecision.actionSource, 23);
        ExpectEqual(keepDecision.lockedLocalPort, std::optional<int>(23));

        // 真拔线释放后 localPhysicalLink 置空 -> 正常触发规则 1 Clear(0)
        leaseIn.localPhysicalLink.reset();
        auto clearDecision = PortHostSync::PortHostAttributionEngine::Evaluate(leaseIn);
        Expect(clearDecision.action == PortHostSync::PortHostAttributionEngine::ActionKind::Clear, "真拔线释放后应发送 Clear(0)");
        ExpectEqual(clearDecision.actionSource, 0);

        // 3) ScreenIpBinding：软断开且未持久化 linkedDisplayKey 的配置绝不串绑劫持剩余活跃显示器
        ScreenIpBinding::BindableProfile softDiscProf;
        softDiscProf.id = "mon-a";
        softDiscProf.name = L"Redmi G Pro 27U";
        softDiscProf.adbEnabled = true;
        softDiscProf.adbAddress = "192.168.1.11:5555";
        softDiscProf.isAutoSoftDisconnected = true; // linkedDisplayKey 为空但处于软断开态

        ScreenIpBinding::BindableProfile activeProf;
        activeProf.id = "mon-b";
        activeProf.name = L"Redmi G Pro 27U";
        activeProf.adbEnabled = true;
        activeProf.adbAddress = "192.168.1.22:5555";

        auto matchedOnExtB = ScreenIpBinding::FindProfileForScreen(extB.stableKey, { laptop, extB }, { softDiscProf, activeProf });
        Expect(matchedOnExtB.has_value() && matchedOnExtB->id == "mon-b", "软断开的 mon-a 绝不能抢占剩余活跃屏 extB");
    });

    // ========================================================================
    // 4. Feature Toggle Disabled -> Immediate Reconnect of All Disconnected
    // ========================================================================
    check("功能开关关闭 (!featureEnabled)：所有已自动软断开显示器 0ms 立即全部重连，且不再触发新断开", [] {
        using namespace OffHostDisconnect;

        auto laptop = MakeDisplay(L"BUILTIN_EDP", L"\\\\.\\DISPLAY0", true, true, 2560, 1600);
        auto ext3 = MakeDisplay(L"\\\\?\\DISPLAY#XMI27B3#5&3333#{guid}", L"\\\\.\\DISPLAY3", false, false);

        MonitorEvaluationInput d1;
        d1.monitorId = "mon-1";
        d1.isOnline = true;
        d1.isAutoSoftDisconnected = true;
        d1.pinnedDisplayKey = L"\\\\?\\DISPLAY#XMI27B3#5&1111#{guid}";
        d1.pinnedLocalPort = 23;
        d1.currentSource = 29;

        MonitorEvaluationInput d2;
        d2.monitorId = "mon-2";
        d2.isOnline = false;
        d2.isAutoSoftDisconnected = true;
        d2.pinnedDisplayKey = L"\\\\?\\DISPLAY#XMI27B3#5&2222#{guid}";
        d2.pinnedLocalPort = 24;
        d2.currentSource = 29;

        MonitorEvaluationInput activeAway;
        activeAway.monitorId = "mon-3";
        activeAway.isOnline = true;
        activeAway.hasPhysicalDisplay = true;
        activeAway.physicalDisplayKey = ext3.stableKey;
        activeAway.lockedLocalPort = 23;
        activeAway.currentSource = 29;

        Coordinator coord;
        auto actions = coord.Evaluate(5000, /*featureEnabled=*/false, { laptop, ext3 }, { d1, d2, activeAway });
        ExpectEqual(actions.size(), size_t(2), "关闭开关应立即产出全部 2 台已软断开屏幕的 Reconnect");
        Expect(actions[0].kind == ActionKind::Reconnect && actions[0].monitorId == "mon-1");
        Expect(actions[0].reconnectReason == ReconnectReason::FeatureDisabled);
        Expect(actions[1].kind == ActionKind::Reconnect && actions[1].monitorId == "mon-2");
        Expect(actions[1].reconnectReason == ReconnectReason::FeatureDisabled);

        // 即使经过 5 秒，activeAway 在开关关闭期间也绝不会断开
        coord.NotifyReconnectSucceeded("mon-1");
        coord.NotifyReconnectSucceeded("mon-2");
        d1.isAutoSoftDisconnected = false;
        d2.isAutoSoftDisconnected = false;
        Expect(coord.Evaluate(10000, /*featureEnabled=*/false, { laptop, ext3 }, { d1, d2, activeAway }).empty(),
            "功能关闭期间绝不触发任何新断开");
    });

    // ========================================================================
    // 5. IsDisplayVisiblyOnLocalHost (OS Headless Keep-Alive vs Peer Visibility)
    // ========================================================================
    check("IsDisplayVisiblyOnLocalHost 测试矩阵（在线异机/在线本机/离线 fail-open/未知端口/0ms 乐观切回）", [] {
        using namespace OffHostDisconnect;

        MonitorEvaluationInput base;
        base.monitorId = "mon-xmi";
        base.hasPhysicalDisplay = true;
        base.physicalDisplayKey = L"\\\\?\\DISPLAY#XMI27B3#5&1111#{guid}";
        base.lockedLocalPort = 23; // Windows = HDMI 1

        // 1) 在线且明确 OnOtherHost -> false（虽然 OS 层防无头保活，但 Peer 层真实不可见）
        {
            MonitorEvaluationInput in = base;
            in.isOnline = true;
            in.currentSource = 29; // Mac = DP
            Expect(!IsDisplayVisiblyOnLocalHost(in), "在线 OnOtherHost 必须返回 false");
        }

        // 2) 在线且 OnLocalHost -> true
        {
            MonitorEvaluationInput in = base;
            in.isOnline = true;
            in.currentSource = 23;
            Expect(IsDisplayVisiblyOnLocalHost(in), "在线 OnLocalHost 必须返回 true");
        }

        // 3) 离线（!isOnline）即便上次缓存为 OnOtherHost -> true（fail-open）
        {
            MonitorEvaluationInput in = base;
            in.isOnline = false;
            in.currentSource = 29;
            Expect(IsDisplayVisiblyOnLocalHost(in), "离线即使缓存为 OnOtherHost 也必须 fail-open 返回 true");
        }

        // 4) 未知本机端口 / 非法输入源 -> true（fail-open）
        {
            MonitorEvaluationInput inUnknownPort = base;
            inUnknownPort.isOnline = true;
            inUnknownPort.lockedLocalPort.reset();
            inUnknownPort.pinnedLocalPort.reset();
            inUnknownPort.currentSource = 29;
            Expect(IsDisplayVisiblyOnLocalHost(inUnknownPort), "未知本机端口必须 fail-open 返回 true");

            MonitorEvaluationInput inBadSource = base;
            inBadSource.isOnline = true;
            inBadSource.currentSource = -1;
            Expect(IsDisplayVisiblyOnLocalHost(inBadSource), "非法输入源必须 fail-open 返回 true");
        }

        // 5) pendingLocalSwitchTarget == localPort -> true（0ms 切回立即恢复可见）
        {
            MonitorEvaluationInput in = base;
            in.isOnline = true;
            in.currentSource = 29; // 硬件尚未回报新源
            in.pendingLocalSwitchTarget = 23;
            Expect(IsDisplayVisiblyOnLocalHost(in), "pendingLocalSwitchTarget 命中本机端口应 0ms 立即返回 true");
        }

        // 6) 离线 + peerConfirmedActiveOnPeer == true -> false；离线 + false -> fail-open true
        {
            MonitorEvaluationInput inPeerConfirmed = base;
            inPeerConfirmed.isOnline = false;
            inPeerConfirmed.currentSource = 29;
            inPeerConfirmed.peerConfirmedActiveOnPeer = true;
            Expect(!IsDisplayVisiblyOnLocalHost(inPeerConfirmed),
                "离线且对端实时 PeerLink 确认在用时必须返回 false（不把离线残影当活跃屏）");

            MonitorEvaluationInput inPeerUnconfirmed = base;
            inPeerUnconfirmed.isOnline = false;
            inPeerUnconfirmed.currentSource = 29;
            inPeerUnconfirmed.peerConfirmedActiveOnPeer = false;
            Expect(IsDisplayVisiblyOnLocalHost(inPeerUnconfirmed),
                "离线且无对端佐证时必须保持 fail-open 返回 true");
        }

        // 7) ReconnectReasonName 辅助函数覆盖全部枚举值
        ExpectEqual(std::string(ReconnectReasonName(ReconnectReason::None)), std::string("none"));
        ExpectEqual(std::string(ReconnectReasonName(ReconnectReason::ReturnedToLocalHost)), std::string("returned_to_local_host"));
        ExpectEqual(std::string(ReconnectReasonName(ReconnectReason::FeatureDisabled)), std::string("feature_disabled"));
        ExpectEqual(std::string(ReconnectReasonName(ReconnectReason::OfflineSafetyTimeout)), std::string("offline_safety_timeout"));
        ExpectEqual(std::string(ReconnectReasonName(ReconnectReason::DetachedTargetTakeover)), std::string("detached_target_takeover"));
        ExpectEqual(std::string(ReconnectReasonName(ReconnectReason::DetachedTargetUserSwitch)), std::string("detached_target_user_switch"));
    });

    // ========================================================================
    // 5b. Peer-Corroborated OfflineSafetyTimeout Suppression & Escape Paths
    // ========================================================================
    check("对端佐证抑制 OfflineSafetyTimeout（20s 离线零误重连与零空转）及全安全逃生路径", [] {
        using namespace OffHostDisconnect;

        auto winPortrait = MakeDisplay(L"\\\\?\\DISPLAY#XMI27B3#5&PORTRAIT#{guid}", L"\\\\.\\DISPLAY1", false, true, 2160, 3840, 90);
        auto winLandscape = MakeDisplay(L"\\\\?\\DISPLAY#XMI27B3#5&LANDSCAPE#{guid}", L"\\\\.\\DISPLAY2", false, false, 3840, 2160, 0);

        MonitorEvaluationInput monLand;
        monLand.monitorId = "mon-landscape";
        monLand.isOnline = false; // BLE/ADB 暂时离线
        monLand.isAutoSoftDisconnected = true;
        monLand.pinnedDisplayKey = winLandscape.stableKey;
        monLand.pinnedLocalPort = 23;
        monLand.currentSource = 29;
        monLand.peerConfirmedActiveOnPeer = true;

        // 1) peerConfirmedActiveOnPeer == true 且本机有另一活跃屏 (winPortrait) -> 连续离线 20s 仍不触发 OfflineSafetyTimeout 且无唤醒空转
        {
            Coordinator coord;
            Expect(coord.Evaluate(10000, true, { winPortrait }, { monLand }).empty(), "t=10s 离线起点不重连");
            Expect(!coord.NextWakeupDelayMs(10000).has_value(), "对端佐证抑制期间 NextWakeupDelayMs 必须返回 nullopt（避免空转）");
            Expect(coord.Evaluate(25000, true, { winPortrait }, { monLand }).empty(), "离线满 15s 仍由对端佐证抑制");
            Expect(coord.Evaluate(30000, true, { winPortrait }, { monLand }).empty(), "离线满 20s 仍不得盲目触发 OfflineSafetyTimeout");
            Expect(!coord.NextWakeupDelayMs(30000).has_value(), "离线 20s 仍保持 nullopt（零空转）");

            // 2) 同一场景当 peerConfirmedActiveOnPeer 变为 false（PeerLink 断开或对端释放该屏）-> 立即触发 OfflineSafetyTimeout
            MonitorEvaluationInput monPeerLost = monLand;
            monPeerLost.peerConfirmedActiveOnPeer = false;
            auto escapeOnPeerLost = coord.Evaluate(30100, true, { winPortrait }, { monPeerLost });
            ExpectEqual(escapeOnPeerLost.size(), size_t(1), "对端佐证消失后因已离线 >= 15s 必须立即触发逃生阀");
            Expect(escapeOnPeerLost[0].kind == ActionKind::Reconnect);
            Expect(escapeOnPeerLost[0].reconnectReason == ReconnectReason::OfflineSafetyTimeout);
        }

        // 3) 同一场景当本机失去其他活跃屏（无头风险：activeDisplays 为空，或仅剩另一块同样切往异机的屏）-> 不再抑制，立即触发 OfflineSafetyTimeout
        {
            Coordinator coord;
            Expect(coord.Evaluate(10000, true, { winPortrait }, { monLand }).empty(), "t=10s 建立离线起点");
            Expect(coord.Evaluate(26000, true, { winPortrait }, { monLand }).empty(), "t=26s 仍有 winPortrait 抑制");

            auto escapeNoOtherDisplay = coord.Evaluate(26100, true, {}, { monLand });
            ExpectEqual(escapeNoOtherDisplay.size(), size_t(1), "本机失去其他活跃屏（无头风险）必须立即释放逃生阀");
            Expect(escapeNoOtherDisplay[0].kind == ActionKind::Reconnect);
            Expect(escapeNoOtherDisplay[0].reconnectReason == ReconnectReason::OfflineSafetyTimeout);
        }

        // 3b) 另一块活跃屏也已切往异机（OnOtherHost）-> 本机无可见活跃屏 -> 同样不再抑制
        {
            Coordinator coord;
            MonitorEvaluationInput monPort;
            monPort.monitorId = "mon-portrait";
            monPort.isOnline = true;
            monPort.hasPhysicalDisplay = true;
            monPort.physicalDisplayKey = winPortrait.stableKey;
            monPort.lockedLocalPort = 23;
            monPort.currentSource = 23;

            Expect(coord.Evaluate(10000, true, { winPortrait }, { monPort, monLand }).empty(), "t=10s");
            monPort.currentSource = 29; // 竖屏也切去 Mac
            auto escapeAllAway = coord.Evaluate(26000, true, { winPortrait }, { monPort, monLand });
            ExpectEqual(escapeAllAway.size(), size_t(1), "另一活跃屏也已切往异机时不得继续抑制逃生阀");
            Expect(escapeAllAway[0].kind == ActionKind::Reconnect && escapeAllAway[0].monitorId == "mon-landscape");
            Expect(escapeAllAway[0].reconnectReason == ReconnectReason::OfflineSafetyTimeout);
        }

        // 4) 同一场景当用户本机切回（pendingLocalSwitchTarget == pinnedLocalPort 或 currentSource == pinnedLocalPort）-> 依然 0ms 立即触发 ReturnedToLocalHost
        {
            Coordinator coord;
            Expect(coord.Evaluate(10000, true, { winPortrait }, { monLand }).empty(), "t=10s");
            MonitorEvaluationInput monPendingReturn = monLand;
            monPendingReturn.pendingLocalSwitchTarget = 23;
            auto retPending = coord.Evaluate(12000, true, { winPortrait }, { monPendingReturn });
            ExpectEqual(retPending.size(), size_t(1), "pendingLocalSwitchTarget 命中本机端口必须 0ms 立即重连");
            Expect(retPending[0].kind == ActionKind::Reconnect);
            Expect(retPending[0].reconnectReason == ReconnectReason::ReturnedToLocalHost);

            coord.NotifyReconnectSucceeded("mon-landscape");

            MonitorEvaluationInput monSourceReturn = monLand;
            monSourceReturn.isOnline = true;
            monSourceReturn.currentSource = 23;
            auto retSource = coord.Evaluate(13000, true, { winPortrait }, { monSourceReturn });
            ExpectEqual(retSource.size(), size_t(1), "在线 currentSource == pinnedLocalPort 必须 0ms 立即重连");
            Expect(retSource[0].kind == ActionKind::Reconnect);
            Expect(retSource[0].reconnectReason == ReconnectReason::ReturnedToLocalHost);
        }
    });

    // ========================================================================
    // 5c. Tri-State Availability (QueryFailed / Suspend / WakeGrace) & DP HPD Protection
    // ========================================================================
    check("QueryFailed(>10s)、systemSuspended 与 inWakeGraceWindow 均冻结拔线计时且绝不误杀", [] {
        using namespace OffHostDisconnect;

        auto laptop = MakeDisplay(L"BUILTIN_EDP", L"\\\\.\\DISPLAY0", true, true, 2560, 1600);
        auto extKey = std::wstring(L"\\\\?\\DISPLAY#XMI27B3#5&QFAIL#{guid}");

        // 1) QueryFailed 持续 > 10s（模拟锁屏/UAC ERROR_ACCESS_DENIED）：绝不触发 DropPhysicalUnplug
        {
            Coordinator coord;
            MonitorEvaluationInput mon;
            mon.monitorId = "mon-qfail";
            mon.isOnline = true;
            mon.isAutoSoftDisconnected = true;
            mon.pinnedDisplayKey = extKey;
            mon.pinnedLocalPort = 23;
            mon.currentSource = 29;
            mon.localTransportFamily = SystemDisplay::DisplayTransportFamily::Hdmi;
            mon.targetPhysicallyAvailable = false;
            mon.targetAvailability = TargetAvailability::Unavailable;

            // 先进入 Unavailable 2s 启动 unplugSinceMs
            Expect(coord.Evaluate(1000, true, { laptop }, { mon }).empty(), "t=1s 启动拔线计时");
            ExpectEqual(coord.NextWakeupDelayMs(1000), std::optional<uint64_t>(4000));

            // 切入锁屏 QueryFailed 持续 12s：必须清空 unplugSinceMs 且绝不触发 DropPhysicalUnplug
            mon.targetAvailability = TargetAvailability::QueryFailed;
            Expect(coord.Evaluate(3000, true, { laptop }, { mon }).empty(), "t=3s QueryFailed 冻结拔线计时");
            Expect(!coord.NextWakeupDelayMs(3000).has_value(), "QueryFailed 稳定异机态不挂拔线定时器");
            Expect(coord.Evaluate(15000, true, { laptop }, { mon }).empty(), "QueryFailed 持续 12s 绝不触发 DropPhysicalUnplug");

            // 若在 QueryFailed 期间切回本机：首次尝试重连，随后按 kPostRetrySlowIntervalMs 慢速重试（避免 0ms/600ms 紧循环）
            mon.currentSource = 23;
            auto aFirst = coord.Evaluate(16000, true, { laptop }, { mon });
            ExpectEqual(aFirst.size(), size_t(1), "QueryFailed 切回本机应先发一次重连");
            Expect(aFirst[0].kind == ActionKind::Reconnect);
            ExpectEqual(coord.NextWakeupDelayMs(16000), std::optional<uint64_t>(kPostRetrySlowIntervalMs),
                "QueryFailed 重连后应走慢速定时重试而非 600ms 快速重试");
            Expect(coord.Evaluate(17000, true, { laptop }, { mon }).empty(), "+1000ms 仍在慢速退避内");
            ExpectEqual(coord.Evaluate(18500, true, { laptop }, { mon }).size(), size_t(1), "+2500ms 慢速重试触发");
        }

        // 2) systemSuspended == true：冻结所有阶段（含 1a/1b/1d/2），不发任何 CCD 操作且 NextWakeupDelayMs == nullopt
        {
            Coordinator coord;
            MonitorEvaluationInput monSoft;
            monSoft.monitorId = "mon-susp-soft";
            monSoft.isOnline = true;
            monSoft.isAutoSoftDisconnected = true;
            monSoft.pinnedDisplayKey = extKey;
            monSoft.pinnedLocalPort = 23;
            monSoft.currentSource = 23; // 即使切回本机或关闭功能开关
            monSoft.targetAvailability = TargetAvailability::Unavailable;
            monSoft.systemSuspended = true;

            MonitorEvaluationInput monActive;
            monActive.monitorId = "mon-susp-act";
            monActive.isOnline = true;
            monActive.hasPhysicalDisplay = true;
            monActive.physicalDisplayKey = L"\\\\?\\DISPLAY#XMI27B3#5&ACT#{guid}";
            monActive.lockedLocalPort = 23;
            monActive.currentSource = 29;
            monActive.systemSuspended = true;

            Expect(coord.Evaluate(1000, false, { laptop }, { monSoft, monActive }).empty(), "休眠期间禁用开关也不发射 CCD");
            Expect(coord.Evaluate(12000, true, { laptop }, { monSoft, monActive }).empty(), "休眠持续 11s 绝不触发拔线或断开");
            Expect(!coord.NextWakeupDelayMs(12000).has_value(), "休眠期间无唤醒定时器");
        }

        // 3) inWakeGraceWindow == true：8s 唤醒保护窗口内绝不触发 DropPhysicalUnplug
        {
            Coordinator coord;
            MonitorEvaluationInput mon;
            mon.monitorId = "mon-wake";
            mon.isOnline = true;
            mon.isAutoSoftDisconnected = true;
            mon.pinnedDisplayKey = extKey;
            mon.pinnedLocalPort = 23;
            mon.currentSource = 29;
            mon.targetAvailability = TargetAvailability::Unavailable;
            mon.inWakeGraceWindow = true;

            Expect(coord.Evaluate(1000, true, { laptop }, { mon }).empty(), "t=1s wakeGrace 冻结拔线");
            Expect(coord.Evaluate(7500, true, { laptop }, { mon }).empty(), "t=7.5s (>4s) wakeGrace 仍绝不误杀");
            Expect(!coord.NextWakeupDelayMs(7500).has_value(), "wakeGrace 期间不挂拔线定时器");

            // 唤醒保护结束且仍持续 Unavailable：重新起算 4s 宽限期
            mon.inWakeGraceWindow = false;
            Expect(coord.Evaluate(9000, true, { laptop }, { mon }).empty(), "t=9s 唤醒保护结束后才起算拔线");
            ExpectEqual(coord.NextWakeupDelayMs(9000), std::optional<uint64_t>(4000));
            Expect(coord.Evaluate(12999, true, { laptop }, { mon }).empty(), "3999ms 不早发");
            auto drop = coord.Evaluate(13000, true, { laptop }, { mon });
            ExpectEqual(drop.size(), size_t(1), "满 4s 真拔线触发 DropPhysicalUnplug");
            Expect(drop[0].kind == ActionKind::DropPhysicalUnplug);
        }
    });

    check("DP 口异机 HPD 掉电防 4s 误杀与切回本机 12s (kDpReturnUnplugGraceMs) 真拔线收敛", [] {
        using namespace OffHostDisconnect;

        auto laptop = MakeDisplay(L"BUILTIN_EDP", L"\\\\.\\DISPLAY0", true, true, 2560, 1600);
        auto dpKey = std::wstring(L"\\\\?\\DISPLAY#XMI27B3#5&DP01#{guid}");

        Coordinator coord;
        MonitorEvaluationInput mon;
        mon.monitorId = "mon-dp";
        mon.isOnline = true;
        mon.isAutoSoftDisconnected = true;
        mon.pinnedDisplayKey = dpKey;
        mon.pinnedLocalPort = 29;
        mon.currentSource = 23; // 切去 Mac (HDMI1)
        mon.localTransportFamily = SystemDisplay::DisplayTransportFamily::Dp;
        mon.targetAvailability = TargetAvailability::Unavailable; // DP 切去异机后显卡侧常掉 HPD

        // 1) 在线且明确 OnOtherHost：即使持续 Unavailable 20s 也绝不误杀，也不挂拔线定时器
        Expect(coord.Evaluate(1000, true, { laptop }, { mon }).empty(), "DP 异机掉 HPD t=1s");
        Expect(coord.Evaluate(6000, true, { laptop }, { mon }).empty(), "DP 异机掉 HPD >4s 绝不误杀");
        Expect(coord.Evaluate(21000, true, { laptop }, { mon }).empty(), "DP 异机掉 HPD 20s 仍维持软断开账本");
        Expect(!coord.NextWakeupDelayMs(21000).has_value(), "DP 异机掉 HPD 不应挂空转拔线定时器");

        // 2) 离线但 peerConfirmedActiveOnPeer == true：同样绝不误杀
        mon.isOnline = false;
        mon.peerConfirmedActiveOnPeer = true;
        Expect(coord.Evaluate(26000, true, { laptop }, { mon }).empty(), "DP 离线但对端确认在用仍绝不误杀");

        // 3) 切回本机 (currentSource=29) 且 HPD 仍 Unavailable：使用 12s 宽限期而非 4s，同时正常阶梯重连
        mon.isOnline = true;
        mon.peerConfirmedActiveOnPeer = false;
        mon.currentSource = 29;
        auto ret0 = coord.Evaluate(30000, true, { laptop }, { mon });
        ExpectEqual(ret0.size(), size_t(1), "DP 切回本机 0ms 立即尝试重连");
        Expect(ret0[0].kind == ActionKind::Reconnect);
        Expect(ret0[0].reconnectReason == ReconnectReason::ReturnedToLocalHost);

        // 经过 5s (> 4s 非 DP 宽限期，但 < 12s DP 宽限期)：不得触发 DropPhysicalUnplug
        auto at5s = coord.Evaluate(35000, true, { laptop }, { mon });
        for (auto const& act : at5s)
        {
            Expect(act.kind != ActionKind::DropPhysicalUnplug, "DP 切回本机 5s 内绝不得按 4s 误杀");
        }
        auto at11999 = coord.Evaluate(41999, true, { laptop }, { mon });
        for (auto const& act : at11999)
        {
            Expect(act.kind != ActionKind::DropPhysicalUnplug, "DP 切回本机 11.999s 仍不得提前 DropPhysicalUnplug");
        }

        // 持续 Unavailable 满 12000ms (kDpReturnUnplugGraceMs)：收敛为 DropPhysicalUnplug
        auto at12s = coord.Evaluate(42000, true, { laptop }, { mon });
        ExpectEqual(at12s.size(), size_t(1), "DP 切回本机后持续 Unavailable 满 12s 应触发 DropPhysicalUnplug");
        Expect(at12s[0].kind == ActionKind::DropPhysicalUnplug);
    });

    // ========================================================================
    // 5d. Stage 1e: Controlled Orphan Inactive Physical Display Takeover
    // ========================================================================
    check("Stage 1e 孤儿非活动物理屏：异机不扰民、dbActive 门禁、显式点击放行与全 Mac 无头安全取回", [] {
        using namespace OffHostDisconnect;

        auto dispPort = MakeDisplay(L"\\\\?\\DISPLAY#XMI27B3#5&PORT#{guid}", L"\\\\.\\DISPLAY1", false, true, 2160, 3840, 90);
        auto dispLand = MakeDisplay(L"\\\\?\\DISPLAY#XMI27B3#5&LAND#{guid}", L"\\\\.\\DISPLAY2", false, false, 3840, 2160, 0);
        auto laptop = MakeDisplay(L"BUILTIN_EDP", L"\\\\.\\DISPLAY0", true, true, 2560, 1600);

        // 1) 在 Mac 期间 (OnOtherHost) 绝不唤醒；Mac/OSD 切回且 activeInDatabase==false 严格尊重持久单屏不自动扩展；
        //    activeInDatabase==true 时立即触发 DetachedTargetTakeover 且支持 +600ms 阶梯重试（不被 Stage 2 清零）
        {
            Coordinator coord;
            MonitorEvaluationInput orphan;
            orphan.monitorId = "mon-land";
            orphan.isOnline = true;
            orphan.hasPhysicalDisplay = false;
            orphan.isAutoSoftDisconnected = false;
            orphan.hasInactiveAvailableDisplay = true;
            orphan.inactiveAvailableDisplayKey = dispLand.stableKey;
            orphan.inactiveDisplayActiveInDatabase = true;
            orphan.localTransportFamily = SystemDisplay::DisplayTransportFamily::Dp;
            orphan.lockedLocalPort = 29;
            orphan.currentSource = 23; // 当前仍在 Mac

            Expect(coord.Evaluate(1000, true, { dispPort }, { orphan }).empty(), "孤儿屏在 Mac 期间绝不唤醒");
            Expect(!coord.NextWakeupDelayMs(1000).has_value(), "在 Mac 期间不挂唤醒定时器");

            // 切回 Windows 但 activeInDatabase == false（用户持久单屏设置）-> 绝不自动扩展
            orphan.currentSource = 29;
            orphan.inactiveDisplayActiveInDatabase = false;
            Expect(coord.Evaluate(2000, true, { dispPort }, { orphan }).empty(), "activeInDatabase==false 必须尊重持久单屏");

            // activeInDatabase == true -> 0ms 触发 DetachedTargetTakeover
            orphan.inactiveDisplayActiveInDatabase = true;
            auto a0 = coord.Evaluate(3000, true, { dispPort }, { orphan });
            ExpectEqual(a0.size(), size_t(1), "切回本机且 dbActive==true 应立即触发 DetachedTargetTakeover");
            Expect(a0[0].kind == ActionKind::Reconnect);
            Expect(a0[0].reconnectReason == ReconnectReason::DetachedTargetTakeover);
            ExpectEqual(a0[0].displayKey, dispLand.stableKey);

            // 验证 Stage 2 不会清掉 Stage 1e 的重试状态：+600ms 阶梯重试正常触发
            ExpectEqual(coord.NextWakeupDelayMs(3000), std::optional<uint64_t>(600), "Stage 1e 应保留 +600ms 重试定时器");
            Expect(coord.Evaluate(3599, true, { dispPort }, { orphan }).empty(), "+599ms 不早发");
            auto aRetry = coord.Evaluate(3600, true, { dispPort }, { orphan });
            ExpectEqual(aRetry.size(), size_t(1), "+600ms Stage 1e 重试必须正常触发");
            Expect(aRetry[0].reconnectReason == ReconnectReason::DetachedTargetTakeover);
        }

        // 2) 本机用户显式点击 -> DetachedTargetUserSwitch（双 HDMI 无 lastKnownLocalPort 严禁盲猜，锁口/唯一 DP 精准放行，对端占用拒绝）
        {
            Coordinator coord;
            MonitorEvaluationInput dualHdmiOrphan;
            dualHdmiOrphan.monitorId = "mon-hdmi";
            dualHdmiOrphan.isOnline = true;
            dualHdmiOrphan.hasPhysicalDisplay = false;
            dualHdmiOrphan.hasInactiveAvailableDisplay = true;
            dualHdmiOrphan.inactiveAvailableDisplayKey = dispLand.stableKey;
            dualHdmiOrphan.inactiveDisplayActiveInDatabase = false; // 即便数据库为非活跃，可信端口用户显式点击也应唤醒
            dualHdmiOrphan.localTransportFamily = SystemDisplay::DisplayTransportFamily::Hdmi;
            dualHdmiOrphan.lockedLocalPort.reset(); // 双 HDMI 尚未锁口
            dualHdmiOrphan.currentSource = 29;

            // 点击 DP (29) 不匹配 Hdmi 传输族 -> 不误唤醒
            dualHdmiOrphan.pendingLocalSwitchTarget = 29;
            Expect(coord.Evaluate(1000, true, { dispPort }, { dualHdmiOrphan }).empty(),
                "双 HDMI 未锁口时点击 DP(29) 不匹配传输族，不得误唤醒");

            // 双 HDMI 无 lastKnownLocalPort / 未锁口时点击 HDMI 2 (24) -> 存在双 HDMI 歧义，不得盲目激活对端端口
            dualHdmiOrphan.pendingLocalSwitchTarget = 24;
            Expect(coord.Evaluate(1200, true, { dispPort }, { dualHdmiOrphan }).empty(),
                "双 HDMI 未锁口（无 lastKnownLocalPort）时不得盲猜唤醒 HDMI2");

            // 有可信锁口 (24) 且 inactiveLocalPortTrusted==true -> 即使 activeInDatabase==false 也放行 HDMI2，同时拒绝 HDMI1
            dualHdmiOrphan.lockedLocalPort = 24;
            dualHdmiOrphan.inactiveLocalPortTrusted = true;
            dualHdmiOrphan.pendingLocalSwitchTarget = 23;
            Expect(coord.Evaluate(1300, true, { dispPort }, { dualHdmiOrphan }).empty(),
                "有可信锁口 24 时点击另一 HDMI 口 23 不得唤醒");

            dualHdmiOrphan.pendingLocalSwitchTarget = 24;
            auto aClick = coord.Evaluate(1400, true, { dispPort }, { dualHdmiOrphan });
            ExpectEqual(aClick.size(), size_t(1), "可信锁口 24 显式点击应触发 DetachedTargetUserSwitch");
            Expect(aClick[0].kind == ActionKind::Reconnect);
            Expect(aClick[0].reconnectReason == ReconnectReason::DetachedTargetUserSwitch);

            // 若目标端口已被对端占用 (pendingSwitchOwnedByOtherHost==true) -> 即使端口匹配也必须拒绝
            Coordinator ownedCoord;
            MonitorEvaluationInput ownedOrphan = dualHdmiOrphan;
            ownedOrphan.pendingSwitchOwnedByOtherHost = true;
            Expect(ownedCoord.Evaluate(1500, true, { dispPort }, { ownedOrphan }).empty(),
                "pendingSwitchOwnedByOtherHost==true 必须拒绝 DetachedTargetUserSwitch");

            // 唯一物理 DP 口（无 lockedLocalPort，transportFamily==Dp）-> 显式点击 29 放行，点击 23 拒绝，inactiveLocalPortTrusted==false 拒绝
            Coordinator dpCoord;
            MonitorEvaluationInput dpOrphan = dualHdmiOrphan;
            dpOrphan.monitorId = "mon-dp-click";
            dpOrphan.localTransportFamily = SystemDisplay::DisplayTransportFamily::Dp;
            dpOrphan.lockedLocalPort.reset();
            dpOrphan.inactiveLocalPortTrusted.reset();
            dpOrphan.pendingLocalSwitchTarget = 23;
            Expect(dpCoord.Evaluate(1600, true, { dispPort }, { dpOrphan }).empty(),
                "DP 孤儿屏点击 HDMI1 不得唤醒");
            dpOrphan.pendingLocalSwitchTarget = 29;
            dpOrphan.inactiveLocalPortTrusted = false;
            Expect(dpCoord.Evaluate(1700, true, { dispPort }, { dpOrphan }).empty(),
                "inactiveLocalPortTrusted==false 必须拒绝 DP 显式点击唤醒");
            dpOrphan.inactiveLocalPortTrusted = true;
            auto aDpClick = dpCoord.Evaluate(1800, true, { dispPort }, { dpOrphan });
            ExpectEqual(aDpClick.size(), size_t(1), "唯一 DP 孤儿屏显式点击 29 应放行");
            Expect(aDpClick[0].reconnectReason == ReconnectReason::DetachedTargetUserSwitch);
        }

        // 3) 全 Mac 下直接取回横屏：无第 3 屏时先仅 Reconnect 横屏、绝不同批断开竖屏（无无头真空）；
        //    横屏真正进入 activeDisplays 后再平滑断开竖屏；有第 3 屏时同批 Reconnect 严格排在 Disconnect 之前
        {
            Coordinator coord;
            MonitorEvaluationInput monPort;
            monPort.monitorId = "mon-port";
            monPort.isOnline = true;
            monPort.hasPhysicalDisplay = true;
            monPort.physicalDisplayKey = dispPort.stableKey;
            monPort.lockedLocalPort = 23;
            monPort.currentSource = 29; // 竖屏仍在 Mac，被 Headless 守卫保活

            MonitorEvaluationInput monLand;
            monLand.monitorId = "mon-land";
            monLand.isOnline = true;
            monLand.hasPhysicalDisplay = false;
            monLand.hasInactiveAvailableDisplay = true;
            monLand.inactiveAvailableDisplayKey = dispLand.stableKey;
            monLand.inactiveDisplayActiveInDatabase = true;
            monLand.localTransportFamily = SystemDisplay::DisplayTransportFamily::Dp;
            monLand.lockedLocalPort = 29;
            monLand.currentSource = 23; // 初始横屏也在 Mac

            // 竖屏防抖到期但因无第 3 屏进入 waitingOnTopologyForDisconnect
            Expect(coord.Evaluate(1000, true, { dispPort }, { monPort, monLand }).empty());
            Expect(coord.Evaluate(2000, true, { dispPort }, { monPort, monLand }).empty());

            // 用户直接把横屏从 Mac 切回 Windows (29)：此时 activeDisplays 仍只有 [dispPort]
            monLand.currentSource = 29;
            auto step1 = coord.Evaluate(2500, true, { dispPort }, { monPort, monLand });
            ExpectEqual(step1.size(), size_t(1), "全 Mac 取回横屏瞬间只应 Reconnect 横屏，严禁抢先 Disconnect 竖屏");
            Expect(step1[0].kind == ActionKind::Reconnect && step1[0].monitorId == "mon-land");
            Expect(step1[0].reconnectReason == ReconnectReason::DetachedTargetTakeover);

            // 横屏激活进入 activeDisplays = [dispPort, dispLand] 后，竖屏安全断开
            coord.NotifyReconnectSucceeded("mon-land");
            monLand.hasPhysicalDisplay = true;
            monLand.physicalDisplayKey = dispLand.stableKey;
            monLand.hasInactiveAvailableDisplay = false;
            auto step2 = coord.Evaluate(2800, true, { dispPort, dispLand }, { monPort, monLand });
            ExpectEqual(step2.size(), size_t(1), "横屏激活后，等待中的竖屏应立即安全断开");
            Expect(step2[0].kind == ActionKind::Disconnect && step2[0].monitorId == "mon-port");

            // 有第 3 屏 (laptop) 时同批同时满足 Reconnect + Disconnect：Reconnect 严格排第 1，Disconnect 排第 2
            Coordinator batchCoord;
            MonitorEvaluationInput bPort = monPort;
            MonitorEvaluationInput bLand = monLand;
            bLand.hasPhysicalDisplay = false;
            bLand.physicalDisplayKey.clear();
            bLand.hasInactiveAvailableDisplay = true;
            bLand.currentSource = 23;
            Expect(batchCoord.Evaluate(100, true, { laptop, dispPort }, { bPort, bLand }).empty());
            bLand.currentSource = 29;
            auto batch = batchCoord.Evaluate(1000, true, { laptop, dispPort }, { bPort, bLand });
            ExpectEqual(batch.size(), size_t(2), "同批应产出 1 条 Stage 1e Reconnect + 1 条 Stage 2 Disconnect");
            Expect(batch[0].kind == ActionKind::Reconnect && batch[0].monitorId == "mon-land");
            Expect(batch[0].reconnectReason == ReconnectReason::DetachedTargetTakeover);
            Expect(batch[1].kind == ActionKind::Disconnect && batch[1].monitorId == "mon-port");
        }
    });

    // ========================================================================
    // 5e. Stage 1a Unplug Convergence, Slow Retry Cap & Reset, Stage 1e Wake Grace & Trust Gate
    // ========================================================================
    check("Stage 1a (!featureEnabled) 拔线宽限收敛、慢速重试上限 (kMaxSlowReconnectAttempts=12) 与状态变动重置", [] {
        using namespace OffHostDisconnect;

        auto laptop = MakeDisplay(L"BUILTIN_EDP", L"\\\\.\\DISPLAY0", true, true, 2560, 1600);
        auto extKey = std::wstring(L"\\\\?\\DISPLAY#XMI27B3#5&UNPLUG1A#{guid}");

        // 1) Stage 1a (!featureEnabled) HDMI 物理拔线：宽限期内尝试 FeatureDisabled 重连，满 4s 收敛为 DropPhysicalUnplug 并停止重试
        {
            Coordinator coord;
            MonitorEvaluationInput mon;
            mon.monitorId = "mon-1a-hdmi";
            mon.isOnline = true;
            mon.isAutoSoftDisconnected = true;
            mon.pinnedDisplayKey = extKey;
            mon.pinnedLocalPort = 23;
            mon.currentSource = 29;
            mon.localTransportFamily = SystemDisplay::DisplayTransportFamily::Hdmi;
            mon.targetAvailability = TargetAvailability::Unavailable;

            auto a0 = coord.Evaluate(1000, /*featureEnabled=*/false, { laptop }, { mon });
            ExpectEqual(a0.size(), size_t(1), "Stage 1a t=1s 首次仍尝试 FeatureDisabled 重连");
            Expect(a0[0].kind == ActionKind::Reconnect && a0[0].reconnectReason == ReconnectReason::FeatureDisabled);

            // 3999ms 尚不触发 DropPhysicalUnplug
            auto at3999 = coord.Evaluate(4999, false, { laptop }, { mon });
            for (auto const& act : at3999)
            {
                Expect(act.kind != ActionKind::DropPhysicalUnplug, "Stage 1a HDMI 不得在 4s 前提前 DropPhysicalUnplug");
            }

            // 满 4000ms 触发 DropPhysicalUnplug，随后不再无限重试
            auto at4000 = coord.Evaluate(5000, false, { laptop }, { mon });
            ExpectEqual(at4000.size(), size_t(1), "Stage 1a HDMI 拔线满 4s 必须收敛发射 DropPhysicalUnplug");
            Expect(at4000[0].kind == ActionKind::DropPhysicalUnplug);
            Expect(!coord.NextWakeupDelayMs(5000).has_value(), "DropPhysicalUnplug 后必须停止定时器唤醒");
            Expect(coord.Evaluate(10000, false, { laptop }, { mon }).empty(), "DropPhysicalUnplug 后不再无限 2.5s 重试");
        }

        // 2) Stage 1a (!featureEnabled) DP 物理拔线采用 12s 宽限期，唤醒保护窗冻结计时
        {
            Coordinator coord;
            MonitorEvaluationInput mon;
            mon.monitorId = "mon-1a-dp";
            mon.isOnline = true;
            mon.isAutoSoftDisconnected = true;
            mon.pinnedDisplayKey = extKey;
            mon.pinnedLocalPort = 29;
            mon.currentSource = 23;
            mon.localTransportFamily = SystemDisplay::DisplayTransportFamily::Dp;
            mon.targetAvailability = TargetAvailability::Unavailable;
            mon.inWakeGraceWindow = true;

            ExpectEqual(coord.Evaluate(1000, false, { laptop }, { mon }).size(), size_t(1), "wakeGrace 下首次尝试 FeatureDisabled");
            auto at15sWake = coord.Evaluate(16000, false, { laptop }, { mon });
            for (auto const& act : at15sWake)
            {
                Expect(act.kind != ActionKind::DropPhysicalUnplug, "wakeGrace 期间 Stage 1a 绝不触发拔线丢弃");
            }

            mon.inWakeGraceWindow = false;
            coord.Evaluate(20000, false, { laptop }, { mon });
            auto at25s = coord.Evaluate(25000, false, { laptop }, { mon });
            for (auto const& act : at25s)
            {
                Expect(act.kind != ActionKind::DropPhysicalUnplug, "Stage 1a DP 5s 不得按 4s 提前丢弃");
            }
            auto at32s = coord.Evaluate(32000, false, { laptop }, { mon });
            ExpectEqual(at32s.size(), size_t(1), "Stage 1a DP 满 12s 必须收敛发射 DropPhysicalUnplug");
            Expect(at32s[0].kind == ActionKind::DropPhysicalUnplug);
        }

        // 3) 慢速重试上限 kMaxSlowReconnectAttempts (12) + 状态变动重置（currentSource / pendingLocalSwitchTarget / avail 恢复）
        {
            Coordinator coord;
            MonitorEvaluationInput orphan;
            orphan.monitorId = "mon-slow-cap";
            orphan.isOnline = true;
            orphan.hasPhysicalDisplay = false;
            orphan.hasInactiveAvailableDisplay = true;
            orphan.inactiveAvailableDisplayKey = extKey;
            orphan.inactiveDisplayActiveInDatabase = true;
            orphan.inactiveLocalPortTrusted = true;
            orphan.localTransportFamily = SystemDisplay::DisplayTransportFamily::Dp;
            orphan.lockedLocalPort = 29;
            orphan.currentSource = 29;
            orphan.targetAvailability = TargetAvailability::Available;

            // t=1000: 首次 0ms + 三轮快速重试 (+600 / +1400 / +2600)
            ExpectEqual(coord.Evaluate(1000, true, { laptop }, { orphan }).size(), size_t(1), "0ms 首次尝试");
            ExpectEqual(coord.Evaluate(1600, true, { laptop }, { orphan }).size(), size_t(1), "+600ms 快速重试 #1");
            ExpectEqual(coord.Evaluate(2400, true, { laptop }, { orphan }).size(), size_t(1), "+1400ms 快速重试 #2");
            ExpectEqual(coord.Evaluate(3600, true, { laptop }, { orphan }).size(), size_t(1), "+2600ms 快速重试 #3");

            // 连续 12 次慢速重试（每 2500ms 一次）
            uint64_t t = 3600;
            for (uint32_t i = 0; i < kMaxSlowReconnectAttempts; ++i)
            {
                ExpectEqual(coord.NextWakeupDelayMs(t), std::optional<uint64_t>(kPostRetrySlowIntervalMs),
                    "未达上限时应预约 2500ms 慢速重试");
                t += kPostRetrySlowIntervalMs;
                auto retryAct = coord.Evaluate(t, true, { laptop }, { orphan });
                ExpectEqual(retryAct.size(), size_t(1), "第 " + std::to_string(i + 1) + " 次慢速重试应触发");
                Expect(retryAct[0].reconnectReason == ReconnectReason::DetachedTargetTakeover);
            }

            // 达限后自动停止定时唤醒（NextWakeupDelayMs == nullopt），后续不再发射
            Expect(!coord.NextWakeupDelayMs(t).has_value(), "达到 kMaxSlowReconnectAttempts 后必须停止定时唤醒");
            t += kPostRetrySlowIntervalMs * 4;
            Expect(coord.Evaluate(t, true, { laptop }, { orphan }).empty(), "超限后不得再无限触发慢速重试");
            Expect(!coord.NextWakeupDelayMs(t).has_value(), "超限后保持 0 定时唤醒");

            // 变动 1：用户再次显式点击 (pendingLocalSwitchTarget 变更) -> 清零 slowRetryCount 并立即触发 0ms 重连
            orphan.pendingLocalSwitchTarget = 29;
            t += 100;
            auto afterClick = coord.Evaluate(t, true, { laptop }, { orphan });
            ExpectEqual(afterClick.size(), size_t(1), "pendingLocalSwitchTarget 变化应重置慢速上限并立即触发");
            Expect(afterClick[0].reconnectReason == ReconnectReason::DetachedTargetUserSwitch);
            ExpectEqual(coord.NextWakeupDelayMs(t), std::optional<uint64_t>(600), "重置后恢复快速阶梯重试");
        }

        // 4) QueryFailed (slowRetryOnly) 达 12 次慢速上限停止，avail 从 QueryFailed -> Available 立即清零并重连
        {
            Coordinator coord;
            MonitorEvaluationInput mon;
            mon.monitorId = "mon-qfail-cap";
            mon.isOnline = true;
            mon.isAutoSoftDisconnected = true;
            mon.pinnedDisplayKey = extKey;
            mon.pinnedLocalPort = 29;
            mon.currentSource = 29;
            mon.targetAvailability = TargetAvailability::QueryFailed;

            uint64_t t = 1000;
            ExpectEqual(coord.Evaluate(t, true, { laptop }, { mon }).size(), size_t(1), "QueryFailed 首次尝试");
            for (uint32_t i = 0; i < kMaxSlowReconnectAttempts; ++i)
            {
                t += kPostRetrySlowIntervalMs;
                ExpectEqual(coord.Evaluate(t, true, { laptop }, { mon }).size(), size_t(1), "QueryFailed 慢速重试");
            }
            Expect(!coord.NextWakeupDelayMs(t).has_value(), "QueryFailed 满 12 次后必须停止定时唤醒");
            t += kPostRetrySlowIntervalMs;
            Expect(coord.Evaluate(t, true, { laptop }, { mon }).empty(), "QueryFailed 超限静默");

            // QueryFailed -> Available：立即清零慢速计数并触发 0ms 重连
            mon.targetAvailability = TargetAvailability::Available;
            t += 500;
            auto recovered = coord.Evaluate(t, true, { laptop }, { mon });
            ExpectEqual(recovered.size(), size_t(1), "avail 从 QueryFailed 恢复为 Available 必须立即重置并重连");
            Expect(recovered[0].kind == ActionKind::Reconnect);
        }
    });

    check("Stage 1e 唤醒保护窗暂缓 DetachedTargetTakeover 但放行显式点击 + 不可信端口拦截 Takeover", [] {
        using namespace OffHostDisconnect;

        auto dispPort = MakeDisplay(L"\\\\?\\DISPLAY#XMI27B3#5&PORT#{guid}", L"\\\\.\\DISPLAY1", false, true, 2160, 3840, 90);
        auto dispLandKey = std::wstring(L"\\\\?\\DISPLAY#XMI27B3#5&LAND#{guid}");

        // 1) 8s 唤醒保护窗 (inWakeGraceWindow==true) 内暂缓 DetachedTargetTakeover，防止与 Windows 自身恢复抢跑
        Coordinator coord;
        MonitorEvaluationInput orphan;
        orphan.monitorId = "mon-wake-1e";
        orphan.isOnline = true;
        orphan.hasPhysicalDisplay = false;
        orphan.hasInactiveAvailableDisplay = true;
        orphan.inactiveAvailableDisplayKey = dispLandKey;
        orphan.inactiveDisplayActiveInDatabase = true;
        orphan.inactiveLocalPortTrusted = true;
        orphan.localTransportFamily = SystemDisplay::DisplayTransportFamily::Dp;
        orphan.lockedLocalPort = 29;
        orphan.currentSource = 29;
        orphan.inWakeGraceWindow = true;

        Expect(coord.Evaluate(1000, true, { dispPort }, { orphan }).empty(),
            "inWakeGraceWindow==true 期间必须暂缓 DetachedTargetTakeover");
        Expect(!coord.NextWakeupDelayMs(1000).has_value(), "暂缓期间不挂无效重试定时器");

        // 唤醒保护窗内用户显式点击 -> 仍立即触发 DetachedTargetUserSwitch（不受唤醒窗阻塞）
        orphan.pendingLocalSwitchTarget = 29;
        auto explicitInWake = coord.Evaluate(1500, true, { dispPort }, { orphan });
        ExpectEqual(explicitInWake.size(), size_t(1), "用户显式点击在唤醒保护窗内不得被阻塞");
        Expect(explicitInWake[0].reconnectReason == ReconnectReason::DetachedTargetUserSwitch);

        // 唤醒保护窗结束后，无 pending 点击时自动 DetachedTargetTakeover 恢复触发
        Coordinator postWakeCoord;
        orphan.pendingLocalSwitchTarget.reset();
        orphan.inWakeGraceWindow = false;
        auto takeoverAfterWake = postWakeCoord.Evaluate(9000, true, { dispPort }, { orphan });
        ExpectEqual(takeoverAfterWake.size(), size_t(1), "唤醒保护窗结束后 DetachedTargetTakeover 应正常触发");
        Expect(takeoverAfterWake[0].reconnectReason == ReconnectReason::DetachedTargetTakeover);

        // 2) inactiveLocalPortTrusted == false -> 即使 lockedLocalPort/dbActive/OnLocalHost 均成立也绝不 Takeover
        Coordinator untrustedCoord;
        orphan.inactiveLocalPortTrusted = false;
        Expect(untrustedCoord.Evaluate(10000, true, { dispPort }, { orphan }).empty(),
            "inactiveLocalPortTrusted==false 必须阻断 DetachedTargetTakeover");
    });

    // ========================================================================
    // 6. Non-Windows CcdSoftDisconnectManager Safe Stubs
    // ========================================================================
    check("SystemDisplay::CcdSoftDisconnectManager 非 Windows 平台空桩与诊断输出参数安全可调", [] {
#ifndef _WIN32
        auto& mgr = SystemDisplay::CcdSoftDisconnectManager::Instance();
        Expect(!SystemDisplay::CcdSoftDisconnectManager::HasDisconnectedDisplaysAtomic(), "原子标记默认 false");
        Expect(!mgr.IsTargetPhysicallyAvailable(L"EDID_1"), "非 Win32 IsTargetPhysicallyAvailable 返回 false");
        Expect(!mgr.IsSoftDisconnected(L"EDID_1"), "非 Win32 IsSoftDisconnected 返回 false");
        Expect(!mgr.SoftDisconnect(L"EDID_1"), "非 Win32 1 参 SoftDisconnect 返回 false");
        Expect(!mgr.SoftReconnect(L"EDID_1"), "非 Win32 1 参 SoftReconnect 返回 false");
        SystemDisplay::CcdOperationDiagnostics diag{};
        Expect(!mgr.SoftDisconnect(L"EDID_1", &diag), "非 Win32 2 参 SoftDisconnect 返回 false");
        ExpectEqual(diag.branch, std::string("unsupported_platform"));
        Expect(!mgr.SoftReconnect(L"EDID_1", &diag), "非 Win32 2 参 SoftReconnect 返回 false");
        ExpectEqual(diag.branch, std::string("unsupported_platform"));
        mgr.ForgetDisconnected(L"EDID_1");
        mgr.RestoreAll();
#endif
    });

    std::cout << "\n结果: " << (total - failed) << "/" << total << " 通过\n";
    return failed == 0 ? 0 : 1;
}
