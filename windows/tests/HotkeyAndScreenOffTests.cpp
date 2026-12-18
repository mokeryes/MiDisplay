#include "../AudioOutputMonitor.h"
#include "../BrightnessScreenOff.h"
#include "../GlobalHotkeys.h"
#include "../HotkeyConfig.h"
#include "../VolumeKeyPolicy.h"

#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

namespace
{
    void Require(bool condition, char const* message)
    {
        if (!condition) throw std::runtime_error(message);
    }

    bool ApproxEqual(double a, double b, double eps = 1e-6)
    {
        return std::fabs(a - b) <= eps;
    }

    void TestHotkeyBindingValidationAndFormatting()
    {
        using namespace Hotkeys;

        // 禁止普通字符/方向键裸绑、单 Shift、Esc 与纯修饰键；允许 F1–F24 单键或搭配任意修饰键直绑
        Require(!HotkeyBinding('A', 0).IsValid(), "Bare letter must be rejected");
        Require(!HotkeyBinding('1', 0).IsValid(), "Bare digit must be rejected");
        Require(!HotkeyBinding(kVkUp, 0).IsValid(), "Bare arrow key must be rejected");
        Require(!HotkeyBinding(kVkSpace, 0).IsValid(), "Bare Space must be rejected");
        Require(!HotkeyBinding('A', kModShift).IsValid(), "Shift-only letter binding must be rejected");
        Require(!HotkeyBinding(kVkEscape, 0).IsValid(), "Bare Escape must be rejected");
        Require(!HotkeyBinding(kVkEscape, kModControl | kModAlt).IsValid(), "Modified Escape must be rejected");
        Require(!HotkeyBinding(kVkShift, kModControl).IsValid(), "Modifier key as main VK must be rejected");
        Require(!HotkeyBinding(kVkControl, kModAlt).IsValid(), "Ctrl as main VK must be rejected");
        Require(!HotkeyBinding(kVkMenu, kModControl).IsValid(), "Alt as main VK must be rejected");
        Require(!HotkeyBinding(kVkLWin, kModControl).IsValid(), "LWin as main VK must be rejected");
        Require(!HotkeyBinding(kVkCapital, kModControl).IsValid(), "CapsLock must be rejected");
        Require(!HotkeyBinding(0, kModControl).IsValid(), "Zero VK must be rejected");
        Require(!HotkeyBinding(0xFFu, kModControl).IsValid(), "Out-of-range VK must be rejected");
        Require(!HotkeyBinding::IsBindableVk(0xE5u), "IME VK_PROCESSKEY (229) must not be treated as bindable VK");
        Require(!HotkeyBinding(0xE5u, 0).IsValid(), "Bare IME VK_PROCESSKEY must be rejected");
        Require(!HotkeyBinding(0xE5u, kModControl).IsValid(), "Modified IME VK_PROCESSKEY must be rejected");
        Require(!HotkeyBinding::IsBindableVk(0xE7u), "VK_PACKET must not be treated as bindable VK");
        Require(!HotkeyBinding::IsBindableVk(0x19u), "IME Kanji/Hanja mode key must not be bindable");
        Require(!HotkeyBinding::IsBindableVk(0xADu), "VK_VOLUME_MUTE must be reserved for dedicated volume capture");
        Require(!HotkeyBinding::IsBindableVk(0xAEu), "VK_VOLUME_DOWN must be reserved for dedicated volume capture");
        Require(!HotkeyBinding::IsBindableVk(0xAFu), "VK_VOLUME_UP must be reserved for dedicated volume capture");

        // F1–F24 功能键单键直绑与 Shift+Fn
        auto bareF1 = HotkeyBinding::MakeValid(kVkF1, 0);
        Require(bareF1.has_value() && bareF1->IsValid(), "Bare F1 must be valid");
        Require(bareF1->DisplayStringW() == L"F1", "Bare F1 display format must be 'F1'");
        Require(bareF1->DisplayStringUtf8() == "F1", "Bare F1 UTF-8 format must be 'F1'");

        auto bareF2 = HotkeyBinding::MakeValid(kVkF1 + 1, 0);
        Require(bareF2.has_value() && bareF2->DisplayStringW() == L"F2", "Bare F2 must be valid");

        auto bareF24 = HotkeyBinding::MakeValid(kVkF24, 0);
        Require(bareF24.has_value() && bareF24->DisplayStringW() == L"F24", "Bare F24 must be valid");

        auto shiftF2 = HotkeyBinding::MakeValid(kVkF1 + 1, kModShift);
        Require(shiftF2.has_value() && shiftF2->DisplayStringW() == L"Shift + F2", "Shift + F2 must be valid");

        // 合法组合键与修饰位掩码归一化
        auto b1 = HotkeyBinding::MakeValid('1', kModControl | kModAlt);
        Require(b1.has_value() && b1->IsValid(), "Ctrl + Alt + 1 must be valid");
        Require(b1->DisplayStringW() == L"Ctrl + Alt + 1", "Ctrl + Alt + 1 display format mismatch");
        Require(b1->DisplayStringUtf8() == "Ctrl + Alt + 1", "Ctrl + Alt + 1 UTF-8 format mismatch");

        auto b2 = HotkeyBinding::MakeValid(kVkF1, kModAlt | kModNoRepeat);
        Require(b2.has_value() && b2->modifiers == kModAlt, "MOD_NOREPEAT must be masked out of stored modifiers");
        Require(b2->DisplayStringW() == L"Alt + F1", "Alt + F1 display format mismatch");

        auto b3 = HotkeyBinding::MakeValid(kVkUp, kModControl | kModShift | kModWin);
        Require(b3.has_value(), "Ctrl + Shift + Win + Up must be valid");
        Require(b3->DisplayStringW() == L"Ctrl + Shift + Win + Up", "Modifier ordering mismatch");

        auto b4 = HotkeyBinding::MakeValid(kVkOemMinus, kModAlt);
        Require(b4.has_value() && b4->DisplayStringW() == L"Alt + -", "OEM minus display format mismatch");

        auto b5 = HotkeyBinding::MakeValid(kVkOemPlus, kModAlt);
        Require(b5.has_value() && b5->DisplayStringW() == L"Alt + =", "OEM plus display format mismatch");
    }

    void TestHotkeyConfigActionsConflictsAndJson()
    {
        using namespace Hotkeys;

        // 动作元数据校验（4 路信号源 ID + 2 路亮度 + MOD_NOREPEAT 策略）
        Require(HotkeyActionSourceId(HotkeyAction::SwitchDp) == 29, "DP sourceId must be 29");
        Require(HotkeyActionSourceId(HotkeyAction::SwitchHdmi1) == 23, "HDMI1 sourceId must be 23");
        Require(HotkeyActionSourceId(HotkeyAction::SwitchHdmi2) == 24, "HDMI2 sourceId must be 24");
        Require(HotkeyActionSourceId(HotkeyAction::SwitchUsbc) == 30, "USB-C sourceId must be 30");
        Require(!HotkeyActionSourceId(HotkeyAction::BrightnessUp).has_value(), "BrightnessUp has no sourceId");
        Require(!HotkeyActionSourceId(HotkeyAction::BrightnessDown).has_value(), "BrightnessDown has no sourceId");

        for (auto action : kAllHotkeyActions)
        {
            Require(HotkeyActionFromId(HotkeyActionId(action)) == action, "Hotkey ID round-trip must match");
            Require(ParseHotkeyActionKey(HotkeyActionKey(action)) == action, "Hotkey key round-trip must match");
            Require(ShouldUseNoRepeat(action) == IsInputSwitchAction(action),
                "Only input switch actions should use MOD_NOREPEAT");
        }

        // 默认控制目标路由模式
        HotkeyConfig cfg;
        Require(cfg.inputSwitchTarget.mode == ControlTargetMode::AllOnline, "Input switch default must be AllOnline");
        Require(cfg.brightnessTarget.mode == ControlTargetMode::CursorScreen, "Brightness default must be CursorScreen");
        Require(cfg.volumeTarget.mode == ControlTargetMode::CursorScreen, "Volume default must be CursorScreen");
        Require(cfg.BoundCount() == 0, "Fresh config has zero bindings");

        // 合法绑定与跨动作冲突自动消解
        HotkeyBinding combo1('1', kModControl | kModAlt);
        HotkeyBinding combo2('2', kModControl | kModAlt);
        HotkeyBinding comboUp(kVkUp, kModControl | kModAlt);
        HotkeyBinding comboDown(kVkDown, kModControl | kModAlt);

        Require(cfg.SetBinding(HotkeyAction::SwitchDp, combo1), "Bind DP");
        Require(cfg.SetBinding(HotkeyAction::SwitchHdmi1, combo2), "Bind HDMI1");
        Require(cfg.SetBinding(HotkeyAction::BrightnessUp, comboUp), "Bind BrightnessUp");
        Require(cfg.SetBinding(HotkeyAction::BrightnessDown, comboDown), "Bind BrightnessDown");
        Require(cfg.BoundCount() == 4, "Four distinct bindings expected");

        // 把 combo1 改绑到 BrightnessUp，应自动清除 SwitchDp 上的旧绑定
        Require(cfg.SetBinding(HotkeyAction::BrightnessUp, combo1), "Rebind combo1 to BrightnessUp");
        Require(!cfg.Binding(HotkeyAction::SwitchDp).has_value(), "Old conflicting DP binding must be cleared");
        Require(cfg.Binding(HotkeyAction::BrightnessUp) == combo1, "BrightnessUp must hold combo1");
        Require(cfg.FindAction(combo1) == HotkeyAction::BrightnessUp, "FindAction must locate BrightnessUp");
        Require(cfg.BoundCount() == 3, "Conflict resolution must keep total unique bindings at 3");

        // 非法绑定被拒绝且不破坏现有配置
        Require(!cfg.SetBinding(HotkeyAction::SwitchHdmi1, HotkeyBinding('A', kModShift)), "Invalid binding rejected");
        Require(cfg.Binding(HotkeyAction::SwitchHdmi1) == combo2, "Rejected binding must not alter existing binding");

        // 完整 6 项绑定（含单键 F1 / F2 直绑亮度或信号源）+ 全部目标路由模式 JSON 往返
        Require(cfg.SetBinding(HotkeyAction::SwitchDp, HotkeyBinding('1', kModAlt)), "Bind DP Alt+1");
        Require(cfg.SetBinding(HotkeyAction::SwitchHdmi1, HotkeyBinding('2', kModAlt)), "Bind HDMI1 Alt+2");
        Require(cfg.SetBinding(HotkeyAction::SwitchHdmi2, HotkeyBinding('3', kModAlt)), "Bind HDMI2 Alt+3");
        Require(cfg.SetBinding(HotkeyAction::SwitchUsbc, HotkeyBinding('4', kModAlt)), "Bind USBC Alt+4");
        Require(cfg.SetBinding(HotkeyAction::BrightnessDown, HotkeyBinding(kVkF1, 0)), "Bind BrightnessDown bare F1");
        Require(cfg.SetBinding(HotkeyAction::BrightnessUp, HotkeyBinding(kVkF1 + 1, 0)), "Bind BrightnessUp bare F2");
        cfg.inputSwitchTarget = { ControlTargetMode::FixedMonitor, "mon-left-27u" };
        cfg.brightnessTarget = { ControlTargetMode::SelectedMonitor, "" };
        cfg.volumeTarget = { ControlTargetMode::CursorScreen, "" };

        std::string json = SerializeHotkeyConfigJson(cfg);
        auto decoded = DeserializeHotkeyConfigJson(json);
        Require(decoded.has_value(), "JSON deserialization must succeed");
        Require(*decoded == cfg, "Full HotkeyConfig JSON round-trip must be exact");

        // 异常 JSON / 重复组合键 / 非法键容错
        Require(!DeserializeHotkeyConfigJson("not json").has_value(), "Malformed JSON must return nullopt");
        Require(!DeserializeHotkeyConfigJson("[]").has_value(), "Non-object JSON must return nullopt");

        auto partial = DeserializeHotkeyConfigJson(
            R"({"bindings":{"switchDp":{"vk":65,"modifiers":2},"switchHdmi1":{"vk":65,"modifiers":2},"switchHdmi2":{"vk":66,"modifiers":4}}})");
        Require(partial.has_value(), "Partial JSON with duplicates/invalid entries must still parse");
        Require(partial->Binding(HotkeyAction::SwitchDp) == HotkeyBinding('A', kModControl), "First duplicate wins");
        Require(!partial->Binding(HotkeyAction::SwitchHdmi1).has_value(), "Second duplicate dropped");
        Require(!partial->Binding(HotkeyAction::SwitchHdmi2).has_value(), "Shift-only entry dropped");
        Require(partial->inputSwitchTarget.mode == ControlTargetMode::AllOnline, "Missing target falls back to default");
        Require(partial->brightnessTarget.mode == ControlTargetMode::CursorScreen, "Missing brightness target default");
    }

    void TestGlobalHotkeysLifecycle()
    {
        using namespace Hotkeys;

        GlobalHotkeys manager;
        Require(!manager.IsRunning(), "Initially not running");
        Require(!manager.IsSuspended(), "Initially not suspended");

        HotkeyConfig cfg;
        cfg.SetBinding(HotkeyAction::SwitchDp, HotkeyBinding('1', kModControl | kModAlt));
        cfg.SetBinding(HotkeyAction::BrightnessDown, HotkeyBinding(kVkDown, kModControl | kModAlt));

        Require(manager.Start({}), "Start succeeds");
        Require(manager.IsRunning(), "Running after Start");
        manager.ApplyConfig(cfg);
        Require(manager.Config() == cfg, "Config stored after ApplyConfig");

        manager.Suspend();
        Require(manager.IsSuspended(), "Suspended after Suspend()");
        auto resumed = manager.Resume();
        Require(!manager.IsSuspended(), "Not suspended after Resume()");
        (void)resumed;

#ifndef _WIN32
        Require(!GlobalHotkeys::IsBindingPhysicallyHeld(*cfg.Binding(HotkeyAction::BrightnessDown)),
            "Non-Win32 IsBindingPhysicallyHeld stub returns false");
#endif

        manager.Stop();
        Require(!manager.IsRunning(), "Not running after Stop");
    }

    void TestQuickRetapAndInputSupport()
    {
        using namespace Hotkeys;

        // #24：亮度热键未加 MOD_NOREPEAT（保留连发加速）-> 依赖物理规律区分长按连发与快速双击
        Require(!ShouldUseNoRepeat(HotkeyAction::BrightnessDown), "BrightnessDown must not use MOD_NOREPEAT");
        Require(!ShouldUseNoRepeat(HotkeyAction::BrightnessUp), "BrightnessUp must not use MOD_NOREPEAT");
        Require(ClassifyBrightnessPress(false, 5000, 0) == BrightnessPressKind::FreshPress, "Not held -> fresh press");
        Require(ClassifyBrightnessPress(true, 1100, 1000) == BrightnessPressKind::QuickRetap,
            "100ms second WM_HOTKEY is a quick double tap, not auto-repeat");
        Require(ClassifyBrightnessPress(true, 1179, 1000) == BrightnessPressKind::QuickRetap,
            "179ms second WM_HOTKEY is still a quick double tap");
        Require(ClassifyBrightnessPress(true, 1180, 1000) == BrightnessPressKind::Repeat,
            "180ms boundary onward is treated as auto-repeat");
        Require(ClassifyBrightnessPress(true, 1260, 1000) == BrightnessPressKind::Repeat,
            "250ms keyboard repeat delay is auto-repeat");
        Require(ClassifyBrightnessPress(true, 4000, 1000) == BrightnessPressKind::Repeat, "Long hold is repeat");
        Require(ClassifyBrightnessPress(true, 900, 1000) == BrightnessPressKind::Repeat,
            "Tick rollback is never misclassified as a quick retap");

        // #01：SwitchUsbc 保留反序列化，但默认掩码（无 USB-C）下不受支持
        Require(!IsHotkeyActionSupported(HotkeyAction::SwitchUsbc), "SwitchUsbc unsupported under default mask");
        Require(!IsHotkeyActionSupported(HotkeyAction::SwitchUsbc, 0x07), "SwitchUsbc unsupported under 0x07");
        Require(IsHotkeyActionSupported(HotkeyAction::SwitchUsbc, 0x0F), "SwitchUsbc supported when mask has USB-C");
        Require(IsHotkeyActionSupported(HotkeyAction::SwitchDp) && IsHotkeyActionSupported(HotkeyAction::SwitchHdmi1) &&
                IsHotkeyActionSupported(HotkeyAction::SwitchHdmi2),
            "DP / HDMI1 / HDMI2 supported by default");
        Require(IsHotkeyActionSupported(HotkeyAction::BrightnessUp, 0x01) && IsHotkeyActionSupported(HotkeyAction::BrightnessDown, 0x01),
            "Brightness actions are always supported");
        Require(!IsHotkeyActionSupported(HotkeyAction::SwitchHdmi1, 0x01), "HDMI1 unsupported when mask lacks bit1");
        Require(IsHotkeyActionSupported(HotkeyAction::SwitchHdmi1, 0x00), "mask 0 falls back to default 0x07");
    }

    void TestBrightnessTierStepAndClampProtection()
    {
        using namespace Brightness;

        Require(TierStep(0) == 0, "TierStep(0) == 0");
        Require(TierStep(1) == 5, "TierStep(1) == 5");
        Require(TierStep(2) == 8, "TierStep(2) == 8");
        Require(TierStep(5) == 12, "TierStep(5) == 12");

        BrightnessScreenOffStateMachine sm;
        int backlight = 10;

        // 10% -> 5% -> 1%（同一次按住必须卡死在 1%，绝不滑进倒计时或 0%）
        auto a1 = sm.HandleDownPressed(false, backlight);
        Require(a1 == ScreenOffAction::SetBacklight(5, true), "10 -> 5 on initial press");
        Require(!sm.ClampedAtMinimum() && !sm.IsHoldingForScreenOff(), "Not clamped yet at 5");
        backlight = a1.backlight;

        auto a2 = sm.HandleDownPressed(true, backlight);
        Require(a2 == ScreenOffAction::SetBacklight(1, true), "5 -> 1 on repeat");
        Require(sm.ClampedAtMinimum(), "Clamped at 1%");
        Require(!sm.IsHoldingForScreenOff() && !sm.IsScreenOff(), "Must not enter countdown on same hold");
        backlight = a2.backlight;

        // 继续长按连发仍牢牢卡在 1%
        auto a3 = sm.HandleDownPressed(true, backlight);
        Require(a3 == ScreenOffAction::SetBacklight(1, true), "Further repeat stays at 1%");
        Require(sm.ClampedAtMinimum() && !sm.IsHoldingForScreenOff() && !sm.IsScreenOff(),
            "Continued repeat must never enter countdown or screen off");

        // 松手一次解除卡底保护
        auto rel = sm.HandleKeyUp();
        Require(rel == ScreenOffAction::None(), "Release after clamped dim produces no cancel");
        Require(!sm.ClampedAtMinimum(), "Release clears clampedAtMinimum flag");
    }

    void TestBrightness3sHoldCountdownAndEarlyCancel()
    {
        using namespace Brightness;

        BrightnessScreenOffStateMachine sm;

        // 在 1% 且未熄屏时全新按下亮度减 -> 启动 3.0s 倒计时
        auto start = sm.HandleDownPressed(false, 1);
        Require(start == ScreenOffAction::StartHoldCountdown(3000), "Start 3s hold countdown at 1%");
        Require(sm.IsHoldingForScreenOff() && !sm.IsScreenOff(), "Holding state active");

        // 倒计时期间 repeat 不重置、不触发额外动作
        Require(sm.HandleDownPressed(true, 1) == ScreenOffAction::None(), "Repeat during hold is ignored");

        // Tick 进度与剩余秒数验证（3..1，1.0 -> 0.0）
        auto t0 = sm.Tick(0);
        Require(t0.kind == ScreenOffActionKind::UpdateHoldCountdown && t0.remainingSeconds == 3 && ApproxEqual(t0.progress, 1.0),
            "Tick(0): 3s, 1.0");

        auto t999 = sm.Tick(999);
        Require(t999.kind == ScreenOffActionKind::UpdateHoldCountdown && t999.remainingSeconds == 3,
            "Tick(999): still 3s");

        auto t1000 = sm.Tick(1000);
        Require(t1000.kind == ScreenOffActionKind::UpdateHoldCountdown && t1000.remainingSeconds == 2 &&
                ApproxEqual(t1000.progress, 2000.0 / 3000.0),
            "Tick(1000): 2s, 2/3");

        auto t2000 = sm.Tick(2000);
        Require(t2000.kind == ScreenOffActionKind::UpdateHoldCountdown && t2000.remainingSeconds == 1 &&
                ApproxEqual(t2000.progress, 1000.0 / 3000.0),
            "Tick(2000): 1s, 1/3");

        auto t2999 = sm.Tick(2999);
        Require(t2999.kind == ScreenOffActionKind::UpdateHoldCountdown && t2999.remainingSeconds == 1,
            "Tick(2999): still 1s");

        // 未满 3.0s 松手 -> 取消倒计时并保持 1%
        auto cancel = sm.HandleDownReleased();
        Require(cancel == ScreenOffAction::CancelHoldCountdown(true), "Early release cancels countdown and restores HUD at 1");
        Require(!sm.IsHoldingForScreenOff() && !sm.IsScreenOff(), "Not holding and not screen off after cancel");
        Require(sm.Tick(3000) == ScreenOffAction::None(), "Tick after cancel does nothing");
    }

    void TestScreenOffTriggerWakeAndExternalSync()
    {
        using namespace Brightness;

        BrightnessScreenOffStateMachine sm;

        // 满 3.0s 触发软熄屏（写背光 0 + 隐藏倒计时 HUD）
        Require(sm.HandleDownPressed(false, 1) == ScreenOffAction::StartHoldCountdown(3000), "Begin countdown");
        auto off = sm.Tick(3000);
        Require(off == ScreenOffAction::EnterScreenOff(), "Tick(3000) enters screen off");
        Require(off.backlight == 0 && off.hideCountdownHud && !off.showHud, "EnterScreenOff payload");
        Require(sm.IsScreenOff() && !sm.IsHoldingForScreenOff(), "State is now screen off");

        // 松手前残余 repeat 必须屏蔽，防止刚熄屏立刻误唤醒
        Require(sm.HandleDownPressed(true, 0) == ScreenOffAction::None(), "Residual repeat after screen-off ignored");
        Require(sm.HandleDownReleased() == ScreenOffAction::None(), "Release after screen-off");
        Require(sm.IsScreenOff(), "Still screen off after release");

        // 熄屏态单击亮度减 -> 唤醒至 10%，且松手前屏蔽残余 repeat
        auto wakeDown = sm.HandleDownPressed(false, 0);
        Require(wakeDown == ScreenOffAction::SetBacklight(kWakeBacklightLevel, true), "Down wakes to 10%");
        Require(!sm.IsScreenOff(), "Screen-off cleared on wake");
        Require(sm.HandleDownPressed(true, 10) == ScreenOffAction::None(), "Residual repeat after down-wake ignored");
        Require(sm.HandleDownReleased() == ScreenOffAction::None(), "Release after down-wake");

        // 再次进入熄屏，验证单击亮度加同样唤醒至 10%
        Require(sm.HandleDownPressed(false, 1) == ScreenOffAction::StartHoldCountdown(3000), "Begin second countdown");
        Require(sm.HandleHoldTimerCompleted(1) == ScreenOffAction::EnterScreenOff(), "Timer completed enters screen off");
        Require(sm.HandleDownReleased() == ScreenOffAction::None(), "Release after second screen off");

        auto wakeUp = sm.HandleUpPressed(false, 0);
        Require(wakeUp == ScreenOffAction::SetBacklight(kWakeBacklightLevel, true), "Up wakes to 10%");
        Require(!sm.IsScreenOff(), "Screen-off cleared on up-wake");
        Require(sm.HandleUpPressed(true, 10) == ScreenOffAction::None(), "Residual repeat after up-wake ignored");
        Require(sm.HandleUpReleased() == ScreenOffAction::None(), "Release after up-wake");

        // 倒计时期间按下亮度加 -> 取消倒计时并正常提升亮度
        Require(sm.HandleDownPressed(false, 1) == ScreenOffAction::StartHoldCountdown(3000), "Begin third countdown");
        auto upCancel = sm.HandleUpPressed(false, 1);
        Require(upCancel == ScreenOffAction::SetBacklight(6, true), "Up during countdown raises brightness");
        Require(!sm.IsHoldingForScreenOff(), "Countdown cancelled when Up pressed");
        sm.HandleUpReleased();
        sm.HandleDownReleased();

        // 外部背光滑块 (> 0)、切换画面模式、切换信号源同步清除 isScreenOff
        Require(sm.HandleExternalBacklightChanged(0) == ScreenOffAction::None(), "External 0 marks screen off");
        Require(sm.IsScreenOff(), "isScreenOff true after external 0");
        Require(sm.HandleExternalBacklightChanged(35) == ScreenOffAction::None(), "External >0 clears screen off");
        Require(!sm.IsScreenOff(), "isScreenOff cleared by external backlight > 0");

        sm.HandleExternalBacklightChanged(0);
        Require(sm.IsScreenOff(), "isScreenOff true before picture mode switch");
        sm.HandleExternalPictureModeChanged();
        Require(!sm.IsScreenOff(), "isScreenOff cleared by picture mode switch");

        sm.HandleExternalBacklightChanged(0);
        Require(sm.IsScreenOff(), "isScreenOff true before input source switch");
        sm.HandleExternalInputSourceChanged();
        Require(!sm.IsScreenOff(), "isScreenOff cleared by input source switch");

        // 倒计时期间外部改背光 -> 取消倒计时且不恢复 1% HUD
        Require(sm.HandleDownPressed(false, 1) == ScreenOffAction::StartHoldCountdown(3000), "Begin fourth countdown");
        auto extCancel = sm.HandleExternalBacklightChanged(50);
        Require(extCancel == ScreenOffAction::CancelHoldCountdown(false), "External change cancels hold without HUD@1");
        sm.HandleDownReleased();

        // 孤立 repeat（如按住中途切屏到另一台处于 1% 或 0% 的显示器）绝不误触发倒计时或唤醒
        Require(sm.HandleDownPressed(true, 1) == ScreenOffAction::None(), "Orphan repeat at 1% does not start countdown");
        Require(!sm.IsHoldingForScreenOff(), "Still idle after orphan repeat at 1%");
        Require(sm.HandleDownPressed(true, 0) == ScreenOffAction::None(), "Orphan repeat at 0% does not wake");
    }

    void TestAcceleratorAndStateMachineIntegration()
    {
        using namespace Brightness;

        VolumeStepAccelerator accel;
        BrightnessScreenOffStateMachine sm;
        int backlight = 30;

        auto makeStep = [&accel](double now) {
            return [&accel, now](int dir, bool repeat) -> std::optional<int> {
                auto raw = accel.Next(dir, repeat, now);
                if (!raw) return std::nullopt;
                return TierStep(*raw);
            };
        };

        // 第 1 次按下：raw 1 -> 5%，30 -> 25
        auto a1 = sm.HandleDownPressed(false, backlight, makeStep(1.00));
        Require(a1 == ScreenOffAction::SetBacklight(25, true), "First press dims by 5%");
        backlight = a1.backlight;

        // 首次连发：raw 2 -> 8%，25 -> 17
        auto a2 = sm.HandleDownPressed(true, backlight, makeStep(1.50));
        Require(a2 == ScreenOffAction::SetBacklight(17, true), "First repeat dims by 8%");
        backlight = a2.backlight;

        // 节流间隔（< 90ms）内 repeat 被跳过
        auto throttled = sm.HandleDownPressed(true, backlight, makeStep(1.53));
        Require(throttled == ScreenOffAction::None(), "Throttled repeat returns None");

        // 后续连发加速：raw 2 -> 8% (17->9), raw 5 -> 12% (9->1 卡底)
        auto a3 = sm.HandleDownPressed(true, backlight, makeStep(1.61));
        Require(a3 == ScreenOffAction::SetBacklight(9, true), "Second repeat dims by 8%");
        backlight = a3.backlight;

        auto a4 = sm.HandleDownPressed(true, backlight, makeStep(1.72));
        Require(a4 == ScreenOffAction::SetBacklight(1, true), "Third repeat accelerates to 12% and clamps at 1%");
        Require(sm.ClampedAtMinimum() && !sm.IsHoldingForScreenOff(), "Clamped at 1% without entering countdown");
    }

    void TestWindowsAudioEndpointClassification()
    {
        // 显示器数字音频（HDMI / DisplayPort / Thunderbolt）
        Require(ClassifyWindowsEndpoint(kAudioFormFactorDigitalAudioDisplayDevice, "redmi g pro 27u (nvidia high definition audio)") ==
                AudioOutputCategory::Hdmi,
            "DigitalAudioDisplayDevice defaults to Hdmi");
        Require(ClassifyWindowsEndpoint(kAudioFormFactorDigitalAudioDisplayDevice, "dell u2723qe displayport (intel display audio)") ==
                AudioOutputCategory::DisplayPort,
            "DisplayPort keyword maps to DisplayPort");
        Require(ClassifyWindowsEndpoint(kAudioFormFactorDigitalAudioDisplayDevice, "lg ultrafine thunderbolt audio") ==
                AudioOutputCategory::Thunderbolt,
            "Thunderbolt keyword maps to Thunderbolt");

        // 蓝牙 / AirPods / 耳机 / USB 声卡 / 内置扬声器 / 虚拟设备 / 未知
        Require(ClassifyWindowsEndpoint(kAudioFormFactorHeadset, "airpods pro hands-free ag audio") ==
                AudioOutputCategory::Bluetooth,
            "AirPods headset maps to Bluetooth");
        Require(ClassifyWindowsEndpoint(kAudioFormFactorHeadphones, "sony wh-1000xm5 bluetooth stereo") ==
                AudioOutputCategory::Bluetooth,
            "Bluetooth headphones map to Bluetooth");
        Require(ClassifyWindowsEndpoint(kAudioFormFactorHeadphones, "headphones (realtek(r) audio)") ==
                AudioOutputCategory::Headphones,
            "Wired headphones map to Headphones");
        Require(ClassifyWindowsEndpoint(kAudioFormFactorSpeakers, "speakers (usb audio device)") ==
                AudioOutputCategory::Usb,
            "USB audio device maps to Usb");
        Require(ClassifyWindowsEndpoint(kAudioFormFactorSpeakers, "speakers (realtek high definition audio)") ==
                AudioOutputCategory::BuiltIn,
            "Realtek speakers map to BuiltIn");
        Require(ClassifyWindowsEndpoint(kAudioFormFactorLineLevel, "line out (realtek audio)") ==
                AudioOutputCategory::BuiltIn,
            "LineLevel 3.5mm maps to BuiltIn");
        Require(ClassifyWindowsEndpoint(kAudioFormFactorSpeakers, "cable input (vb-audio virtual cable)") ==
                AudioOutputCategory::Virtual,
            "VB-Audio virtual cable maps to Virtual");
        Require(ClassifyWindowsEndpoint(kAudioFormFactorUnknown, "") ==
                AudioOutputCategory::Unknown,
            "Empty unknown form factor maps to Unknown");

        // isExternalDisplayAudio 校验
        Require(AudioOutputEndpointInfo{ AudioOutputCategory::Hdmi, "HDMI" }.isExternalDisplayAudio(), "Hdmi is display audio");
        Require(AudioOutputEndpointInfo{ AudioOutputCategory::DisplayPort, "DP" }.isExternalDisplayAudio(), "DP is display audio");
        Require(AudioOutputEndpointInfo{ AudioOutputCategory::Thunderbolt, "TB" }.isExternalDisplayAudio(), "TB is display audio");
        Require(!AudioOutputEndpointInfo{ AudioOutputCategory::Bluetooth, "AirPods" }.isExternalDisplayAudio(), "Bluetooth is not display audio");
        Require(!AudioOutputEndpointInfo{ AudioOutputCategory::Usb, "USB DAC" }.isExternalDisplayAudio(), "USB is not display audio");
        Require(!AudioOutputEndpointInfo{ AudioOutputCategory::BuiltIn, "Speakers" }.isExternalDisplayAudio(), "BuiltIn is not display audio");
        Require(!AudioOutputEndpointInfo{ AudioOutputCategory::Headphones, "Headphones" }.isExternalDisplayAudio(), "Headphones is not display audio");
        Require(!AudioOutputEndpointInfo{ AudioOutputCategory::Virtual, "Virtual" }.isExternalDisplayAudio(), "Virtual is not display audio");
        Require(!AudioOutputEndpointInfo{ AudioOutputCategory::Unknown, "" }.isExternalDisplayAudio(), "Unknown is not display audio");
    }

    void TestSmartAudioRoutingAndVolumeKeyPolicy()
    {
        const AudioOutputEndpointInfo bluetooth{ AudioOutputCategory::Bluetooth, "AirPods Pro" };
        const AudioOutputEndpointInfo usbDac{ AudioOutputCategory::Usb, "USB DAC" };
        const AudioOutputEndpointInfo builtIn{ AudioOutputCategory::BuiltIn, "Realtek Speakers" };
        const AudioOutputEndpointInfo headphones{ AudioOutputCategory::Headphones, "3.5mm Headphones" };
        const AudioOutputEndpointInfo virtualAudio{ AudioOutputCategory::Virtual, "VB-Audio Virtual" };
        const AudioOutputEndpointInfo unknown{ AudioOutputCategory::Unknown, "" };
        const AudioOutputEndpointInfo hdmi{ AudioOutputCategory::Hdmi, "Redmi G Pro 27U" };
        const AudioOutputEndpointInfo dp{ AudioOutputCategory::DisplayPort, "Redmi G Pro 27U DP" };
        const AudioOutputEndpointInfo tb{ AudioOutputCategory::Thunderbolt, "Thunderbolt Display" };

        // 默认 FollowActiveOutputDevice：非显示器音频 100% 放行
        for (const auto* ep : { &bluetooth, &usbDac, &builtIn, &headphones, &virtualAudio, &unknown })
        {
            Require(!ShouldCaptureMonitorVolume(AudioVolumeRoutingMode::FollowActiveOutputDevice, *ep, true, true),
                "FollowActiveOutputDevice must pass through non-display audio");
        }

        // 默认 FollowActiveOutputDevice：HDMI / DP / Thunderbolt + 光标在外接屏 + 支持音量 -> 接管
        for (const auto* ep : { &hdmi, &dp, &tb })
        {
            Require(ShouldCaptureMonitorVolume(AudioVolumeRoutingMode::FollowActiveOutputDevice, *ep, true, true),
                "FollowActiveOutputDevice must capture external display audio");
            Require(!ShouldCaptureMonitorVolume(AudioVolumeRoutingMode::FollowActiveOutputDevice, *ep, false, true),
                "Must not capture when cursor is not on external monitor");
            Require(!ShouldCaptureMonitorVolume(AudioVolumeRoutingMode::FollowActiveOutputDevice, *ep, true, false),
                "Must not capture when monitor does not support volume");
        }

        // AlwaysControlCursorMonitor：即使当前是耳机/内置扬声器，只要光标在外接屏且支持音量 -> 接管
        for (const auto* ep : { &bluetooth, &builtIn, &headphones, &unknown })
        {
            Require(ShouldCaptureMonitorVolume(AudioVolumeRoutingMode::AlwaysControlCursorMonitor, *ep, true, true),
                "AlwaysControlCursorMonitor must capture regardless of output category");
            Require(!ShouldCaptureMonitorVolume(AudioVolumeRoutingMode::AlwaysControlCursorMonitor, *ep, false, true),
                "AlwaysControlCursorMonitor still requires cursor on external monitor");
            Require(!ShouldCaptureMonitorVolume(AudioVolumeRoutingMode::AlwaysControlCursorMonitor, *ep, true, false),
                "AlwaysControlCursorMonitor still requires monitor volume support");
        }

        // VolumeKeyPolicy::DecideWithAudioRouting 端到端放行/消费与配对 key-up 验证
        VolumeKeyPolicy policy;

        // 1. 蓝牙耳机 + 默认模式 -> 放行（consume == false, action == nullopt）
        auto btDown = policy.DecideWithAudioRouting(
            VolumeKey::Up, true, false, true,
            AudioVolumeRoutingMode::FollowActiveOutputDevice, bluetooth, true, true);
        Require(!btDown.consume && !btDown.action.has_value(), "Bluetooth down must pass through");
        auto btUp = policy.DecideWithAudioRouting(
            VolumeKey::Up, false, false, true,
            AudioVolumeRoutingMode::FollowActiveOutputDevice, bluetooth, true, true);
        Require(!btUp.consume && !btUp.action.has_value(), "Bluetooth up must pass through");

        // 2. HDMI 显示器音频 + 默认模式 -> 消费并产生 VolumeKey::Up 动作，且配对吞掉 key-up
        auto hdmiDown = policy.DecideWithAudioRouting(
            VolumeKey::Up, true, false, true,
            AudioVolumeRoutingMode::FollowActiveOutputDevice, hdmi, true, true);
        Require(hdmiDown.consume && hdmiDown.action.has_value() &&
                hdmiDown.action->key == VolumeKey::Up && !hdmiDown.action->repeat,
            "HDMI down must be captured");
        auto hdmiUp = policy.DecideWithAudioRouting(
            VolumeKey::Up, false, false, true,
            AudioVolumeRoutingMode::FollowActiveOutputDevice, bluetooth, true, true);
        Require(hdmiUp.consume && !hdmiUp.action.has_value(),
            "Paired key-up must still be consumed even if output changed mid-hold");

        // 3. AlwaysControlCursorMonitor + 蓝牙耳机 -> 消费并产生 Mute 动作（长按 repeat 抑制重复静音）
        auto forceMuteDown = policy.DecideWithAudioRouting(
            VolumeKey::Mute, true, false, true,
            AudioVolumeRoutingMode::AlwaysControlCursorMonitor, bluetooth, true, true);
        Require(forceMuteDown.consume && forceMuteDown.action.has_value() &&
                forceMuteDown.action->key == VolumeKey::Mute,
            "AlwaysControlCursorMonitor mute down must be captured");
        auto forceMuteRepeat = policy.DecideWithAudioRouting(
            VolumeKey::Mute, true, false, true,
            AudioVolumeRoutingMode::AlwaysControlCursorMonitor, bluetooth, true, true);
        Require(forceMuteRepeat.consume && !forceMuteRepeat.action.has_value(),
            "Mute repeat must be consumed without firing duplicate action");
        auto forceMuteUp = policy.DecideWithAudioRouting(
            VolumeKey::Mute, false, false, true,
            AudioVolumeRoutingMode::AlwaysControlCursorMonitor, bluetooth, true, true);
        Require(forceMuteUp.consume && !forceMuteUp.action.has_value(), "Mute up must be consumed");

        // 4. 总开关 captureEnabled == false 或存在修饰键 -> 放行
        auto disabledDown = policy.DecideWithAudioRouting(
            VolumeKey::Down, true, false, false,
            AudioVolumeRoutingMode::AlwaysControlCursorMonitor, hdmi, true, true);
        Require(!disabledDown.consume && !disabledDown.action.has_value(), "Disabled capture must pass through");
        policy.DecideWithAudioRouting(
            VolumeKey::Down, false, false, false,
            AudioVolumeRoutingMode::AlwaysControlCursorMonitor, hdmi, true, true);

        auto modifiedDown = policy.DecideWithAudioRouting(
            VolumeKey::Down, true, true, true,
            AudioVolumeRoutingMode::FollowActiveOutputDevice, hdmi, true, true);
        Require(!modifiedDown.consume && !modifiedDown.action.has_value(), "Modified key must pass through");
        policy.DecideWithAudioRouting(
            VolumeKey::Down, false, true, true,
            AudioVolumeRoutingMode::FollowActiveOutputDevice, hdmi, true, true);
    }
} // namespace

int main()
{
    try
    {
        TestHotkeyBindingValidationAndFormatting();
        TestHotkeyConfigActionsConflictsAndJson();
        TestGlobalHotkeysLifecycle();
        TestQuickRetapAndInputSupport();
        TestBrightnessTierStepAndClampProtection();
        TestBrightness3sHoldCountdownAndEarlyCancel();
        TestScreenOffTriggerWakeAndExternalSync();
        TestAcceleratorAndStateMachineIntegration();
        TestWindowsAudioEndpointClassification();
        TestSmartAudioRoutingAndVolumeKeyPolicy();
        std::cout << "Hotkey config, GlobalHotkeys lifecycle, 3s hold screen-off, and smart audio routing tests passed.\n";
        return 0;
    }
    catch (std::exception const& ex)
    {
        std::cerr << "TEST FAILED: " << ex.what() << '\n';
        return 1;
    }
}
