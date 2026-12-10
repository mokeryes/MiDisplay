import Foundation

private struct ScreenOffAssertionFailure: Error, CustomStringConvertible {
    let description: String
}

private func soExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw ScreenOffAssertionFailure(description: message)
    }
}

private func soExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw ScreenOffAssertionFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

func runBrightnessScreenOffTests() {
    setbuf(stdout, nil)
    var passed = 0
    var failed = 0

    func check(_ name: String, _ body: () throws -> Void) {
        do {
            try body()
            passed += 1
            print("  ✓ \(name)")
        } catch {
            failed += 1
            fputs("  ✗ \(name): \(error)\n", stderr)
        }
    }

    print("BrightnessScreenOff:")

    check("正常亮度（25 / 5 / 2）长按 brightnessDown 严格封顶停在 1，继续 repeat 绝不进倒计时或 0") {
        for initial in [25, 5, 2] {
            var sm = BrightnessScreenOffStateMachine()
            var acc = VolumeStepAccelerator()
            var current = initial
            var now: TimeInterval = 10.0

            let stepClosure: (Int, Bool) -> Int? = { dir, rep in
                guard let raw = acc.nextStep(direction: dir, isRepeat: rep, now: now) else { return nil }
                switch raw {
                case 1: return 5
                case 2: return 8
                default: return 12
                }
            }

            // 首次按下
            let firstAction = sm.handle(.downPressed(isRepeat: false), currentBacklight: current, nextStep: stepClosure)
            guard case .setBacklight(let firstTarget, let showHUD) = firstAction else {
                throw ScreenOffAssertionFailure(description: "initial \(initial): expected setBacklight, got \(firstAction)")
            }
            try soExpect(showHUD, "应显示亮度 HUD")
            try soExpect(firstTarget >= 1 && firstTarget < initial, "首帧应递减且 >= 1")
            try soExpect(!sm.isHoldingForScreenOff, "亮度 > 1 按压绝不进入倒计时")
            current = firstTarget

            // 持续按住发送 12 次 repeat（跨越降到 1 之后继续长按）
            for i in 1...12 {
                now = 10.5 + Double(i) * 0.1
                let act = sm.handle(.downPressed(isRepeat: true), currentBacklight: current, nextStep: stepClosure)
                try soExpect(!sm.isHoldingForScreenOff, "同一次按压降至 1 后继续 repeat 绝不启动倒计时")
                switch act {
                case .setBacklight(let target, true):
                    try soExpect(target >= 1, "同一次按压绝不可低于 1")
                    current = target
                case .none:
                    break
                default:
                    throw ScreenOffAssertionFailure(description: "不应触发其他动作: \(act)")
                }
            }

            try soExpectEqual(current, 1, "initial \(initial) 长按后应精准停在 1")
            try soExpectEqual(sm.handle(.downReleased, currentBacklight: current), .none)
        }
    }

    check("已在亮度 1 且松手后，再次按下 brightnessDown 启动 3.0s 倒计时，repeat 维持按住不重置") {
        var sm = BrightnessScreenOffStateMachine()
        let start = sm.handle(.downPressed(isRepeat: false), currentBacklight: 1)
        try soExpectEqual(start, .startHoldCountdown(duration: 3.0))
        try soExpect(sm.isHoldingForScreenOff, "应处于按住倒计时态")

        // 3s 期间持续收到 repeat，不应重新触发 startHoldCountdown 或改变亮度
        for _ in 0..<10 {
            try soExpectEqual(sm.handle(.downPressed(isRepeat: true), currentBacklight: 1), .none)
            try soExpect(sm.isHoldingForScreenOff, "repeat 期间应维持倒计时态")
        }
    }

    check("倒计时未满 3.0s 提前松手：立即取消倒计时并保持亮度 1，迟到的定时器回调被忽略") {
        var sm = BrightnessScreenOffStateMachine()
        try soExpectEqual(sm.handle(.downPressed(isRepeat: false), currentBacklight: 1), .startHoldCountdown(duration: 3.0))
        try soExpectEqual(sm.handle(.downPressed(isRepeat: true), currentBacklight: 1), .none)

        let cancel = sm.handle(.downReleased, currentBacklight: 1)
        try soExpectEqual(cancel, .cancelHoldCountdown(restoreHUDAtOne: true))
        try soExpect(!sm.isHoldingForScreenOff, "松手后应退出倒计时态")

        // 若异步 timer 晚一拍回调，应安全忽略
        try soExpectEqual(sm.handle(.holdTimerCompleted, currentBacklight: 1), .none)
    }

    check("倒计时期间按下 brightnessUp：立即取消倒计时并从 1 正常往上加") {
        var sm = BrightnessScreenOffStateMachine()
        try soExpectEqual(sm.handle(.downPressed(isRepeat: false), currentBacklight: 1), .startHoldCountdown(duration: 3.0))

        let upAction = sm.handle(.upPressed(isRepeat: false), currentBacklight: 1, nextStep: { _, _ in 5 })
        try soExpectEqual(upAction, .setBacklight(6, showHUD: true))
        try soExpect(!sm.isHoldingForScreenOff, "按下亮度加应退出倒计时态")

        // 即使亮度减尚未松手仍有残余 repeat，也不得重启倒计时
        try soExpectEqual(sm.handle(.downPressed(isRepeat: true), currentBacklight: 6), .none)
        try soExpectEqual(sm.handle(.holdTimerCompleted, currentBacklight: 6), .none)
    }

    check("持续按住满 3.0s 进入 0 熄屏，松手前残余 brightnessDown repeat 绝不误唤醒") {
        var sm = BrightnessScreenOffStateMachine()
        try soExpectEqual(sm.handle(.downPressed(isRepeat: false), currentBacklight: 1), .startHoldCountdown(duration: 3.0))
        try soExpectEqual(sm.handle(.holdTimerCompleted, currentBacklight: 1), .enterScreenOff)
        try soExpect(!sm.isHoldingForScreenOff, "满 3s 进入熄屏后不再处于倒计时态")

        // 当前亮度已为 0，手指未抬起时飞来残余 repeat：必须全部忽略
        for _ in 0..<8 {
            try soExpectEqual(sm.handle(.downPressed(isRepeat: true), currentBacklight: 0), .none)
        }

        // 抬起手指解除屏蔽
        try soExpectEqual(sm.handle(.downReleased, currentBacklight: 0), .none)
    }

    check("熄屏态（0）单击 brightnessUp 立即恢复为 10，本次按压 repeat 不叠加，松手后恢复常规步进") {
        var sm = BrightnessScreenOffStateMachine()
        var current = 0

        let wake = sm.handle(.upPressed(isRepeat: false), currentBacklight: current, nextStep: { _, _ in 5 })
        try soExpectEqual(wake, .setBacklight(10, showHUD: true))
        current = 10

        // 手指稍慢抬起产生的 repeat 必须忽略，亮度精准停在 10
        for _ in 0..<5 {
            try soExpectEqual(sm.handle(.upPressed(isRepeat: true), currentBacklight: current, nextStep: { _, _ in 8 }), .none)
        }

        // 松手后再次按 brightnessUp，恢复常规步进（10 -> 15）
        try soExpectEqual(sm.handle(.upReleased, currentBacklight: current), .none)
        let next = sm.handle(.upPressed(isRepeat: false), currentBacklight: current, nextStep: { _, _ in 5 })
        try soExpectEqual(next, .setBacklight(15, showHUD: true))
    }

    check("熄屏态（0）单击 brightnessDown 同样立即恢复为 10，本次按压 repeat 不叠加，松手后恢复常规步进") {
        var sm = BrightnessScreenOffStateMachine()
        var current = 0

        let wake = sm.handle(.downPressed(isRepeat: false), currentBacklight: current, nextStep: { _, _ in 5 })
        try soExpectEqual(wake, .setBacklight(10, showHUD: true))
        current = 10

        // 本次唤醒按压的残余 repeat 必须忽略，不能立刻从 10 往回减
        for _ in 0..<5 {
            try soExpectEqual(sm.handle(.downPressed(isRepeat: true), currentBacklight: current, nextStep: { _, _ in 8 }), .none)
        }

        // 松手后再次按 brightnessDown，恢复常规递减（10 -> 5）
        try soExpectEqual(sm.handle(.downReleased, currentBacklight: current), .none)
        let next = sm.handle(.downPressed(isRepeat: false), currentBacklight: current, nextStep: { _, _ in 5 })
        try soExpectEqual(next, .setBacklight(5, showHUD: true))
    }

    check("面板滑块外部修改亮度时安全中止倒计时并退出熄屏态") {
        var sm = BrightnessScreenOffStateMachine()
        try soExpectEqual(sm.handle(.downPressed(isRepeat: false), currentBacklight: 1), .startHoldCountdown(duration: 3.0))
        try soExpectEqual(sm.handle(.externalBacklightChanged(35), currentBacklight: 1), .cancelHoldCountdown(restoreHUDAtOne: false))
        try soExpect(!sm.isHoldingForScreenOff, "外部改动亮度后应中止倒计时")
        try soExpectEqual(sm.handle(.downPressed(isRepeat: true), currentBacklight: 35), .none)
    }

    check("VolumeKeyPolicy：亮度键抬起精确回报 Released，音量与静音键抬起仍返回 nil") {
        var policy = VolumeKeyPolicy()
        let bDown = VolumeKeyEvent(keyCode: VolumeKeyEvent.keyBrightnessDown, state: .down, isRepeat: false, modifiers: [])
        let bDownUp = VolumeKeyEvent(keyCode: VolumeKeyEvent.keyBrightnessDown, state: .up, isRepeat: false, modifiers: [])
        let bUp = VolumeKeyEvent(keyCode: VolumeKeyEvent.keyBrightnessUp, state: .down, isRepeat: false, modifiers: [])
        let bUpUp = VolumeKeyEvent(keyCode: VolumeKeyEvent.keyBrightnessUp, state: .up, isRepeat: false, modifiers: [])

        try soExpectEqual(policy.decide(event: bDown, shouldCaptureVolume: false, shouldCaptureBrightness: true), .consume(.brightnessDown(isRepeat: false)))
        try soExpectEqual(policy.decide(event: bDownUp, shouldCaptureVolume: false, shouldCaptureBrightness: false), .consume(.brightnessDownReleased))
        try soExpectEqual(policy.decide(event: bUp, shouldCaptureVolume: false, shouldCaptureBrightness: true), .consume(.brightnessUp(isRepeat: false)))
        try soExpectEqual(policy.decide(event: bUpUp, shouldCaptureVolume: false, shouldCaptureBrightness: true), .consume(.brightnessUpReleased))

        // 音量与静音键行为 100% 保持原样
        let vDown = VolumeKeyEvent(keyCode: VolumeKeyEvent.keySoundDown, state: .down, isRepeat: false, modifiers: [])
        let vUp = VolumeKeyEvent(keyCode: VolumeKeyEvent.keySoundDown, state: .up, isRepeat: false, modifiers: [])
        try soExpectEqual(policy.decide(event: vDown, shouldCaptureVolume: true, shouldCaptureBrightness: true), .consume(.volumeDown(isRepeat: false)))
        try soExpectEqual(policy.decide(event: vUp, shouldCaptureVolume: true, shouldCaptureBrightness: true), .consume(nil))
    }

    check("BleProtocol：backlight(0) 正常编解码，越界 -1 / 101 均拒绝") {
        try soExpectEqual(try BleProtocol.Command.backlight(0).encode(), Data("BACKLIGHT 0\n".utf8))
        try soExpectEqual(try BleProtocol.Command.backlight(10).encode(), Data("BACKLIGHT 10\n".utf8))
        try soExpect((try? BleProtocol.Command.backlight(-1).encode()) == nil, "-1 应被拒绝")
        try soExpect((try? BleProtocol.Command.backlight(101).encode()) == nil, "101 应被拒绝")

        let zeroResp = try BleProtocol.Response.decode(Data(#"{"ok":true,"cmd":"BACKLIGHT","backlight":0}"#.utf8))
        try soExpectEqual(zeroResp.backlight, 0)
        let zeroState = try BleProtocol.Response.decode(Data(#"{"ok":true,"cmd":"STATE","source":29,"backlight":0}"#.utf8))
        try soExpectEqual(zeroState.backlight, 0)
        try soExpect((try? BleProtocol.Response.decode(Data(#"{"ok":true,"cmd":"STATE","backlight":-1}"#.utf8))) == nil, "-1 应答非法")
        try soExpect((try? BleProtocol.Response.decode(Data(#"{"ok":true,"cmd":"STATE","backlight":101}"#.utf8))) == nil, "101 应答非法")
    }

    if failed > 0 {
        fputs("❌ BrightnessScreenOffTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    } else {
        print("✅ 全部 \(passed) 项 BrightnessScreenOff 单元测试通过")
    }
}
