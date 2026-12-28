import CoreGraphics
import Foundation

// 零依赖 macOS Core 单元测试（兼容仅装 CommandLineTools 的环境，无需 Xcode/XCTest）
setbuf(stdout, nil)

private var totalTests = 0
private var failedTests = 0

private func runTest(_ name: String, _ body: () throws -> Void) {
    totalTests += 1
    do {
        try body()
        print("  ✓ \(name)")
    } catch {
        failedTests += 1
        fputs("  ✗ \(name): \(error)\n", stderr)
    }
}

private struct AssertionFailure: Error, CustomStringConvertible {
    let description: String
}

private func expect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw AssertionFailure(description: message)
    }
}

private func expectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw AssertionFailure(description: "\(prefix)expected \(expected), got \(actual)")
    }
}

// MARK: - 1. Config.normalize

print("Config:")
runTest("补齐默认 5555 端口并清理空白") {
    try expectEqual(Config.normalize(" 192.168.1.100 \n"), "192.168.1.100:5555")
    try expectEqual(Config.normalize("10.0.0.8:5556"), "10.0.0.8:5556")
}

runTest("拒绝空串和不含点号的无效地址") {
    try expectEqual(Config.normalize(""), nil)
    try expectEqual(Config.normalize("   "), nil)
    try expectEqual(Config.normalize("localhost"), nil)
}

// MARK: - 2. DeviceVolume.parse

print("DeviceVolume:")
runTest("解析标准 media_session 输出") {
    let parsed = DeviceVolume.parse("[V] volume is 18 in range [0..100]")
    try expect(parsed != nil, "should parse standard output")
    try expectEqual(parsed?.value, 18)
    try expectEqual(parsed?.max, 100)
}

runTest("解析边界值与拒绝非法文本") {
    let zero = DeviceVolume.parse("volume is 0 in range [0..15]")
    try expectEqual(zero?.value, 0)
    try expectEqual(zero?.max, 15)
    try expect(DeviceVolume.parse("error: no device") == nil, "should return nil for invalid output")
}

// MARK: - 3. VolumeStepAccelerator

print("VolumeStepAccelerator:")
runTest("慢按保持 ±1 精调") {
    var acc = VolumeStepAccelerator()
    let steps = [1.0, 1.5, 2.0, 2.6].compactMap { acc.nextStep(direction: 1, isRepeat: false, now: $0) }
    try expectEqual(steps, [1, 1, 1, 1])
}

runTest("较快连按平滑升档 1 → 2 → 5") {
    var acc = VolumeStepAccelerator()
    let steps = [1.0, 1.25, 1.50, 1.75, 2.00, 2.25].compactMap { acc.nextStep(direction: 1, isRepeat: false, now: $0) }
    try expectEqual(steps, [1, 2, 2, 2, 5, 5])
}

runTest("极快连按更快升至 5") {
    var acc = VolumeStepAccelerator()
    let steps = [1.0, 1.14, 1.28, 1.42].compactMap { acc.nextStep(direction: 1, isRepeat: false, now: $0) }
    try expectEqual(steps, [1, 2, 5, 5])
}

runTest("反向按键立即回落 ±1") {
    var acc = VolumeStepAccelerator()
    _ = acc.nextStep(direction: 1, isRepeat: false, now: 1.00)
    _ = acc.nextStep(direction: 1, isRepeat: false, now: 1.14)
    try expectEqual(acc.nextStep(direction: 1, isRepeat: false, now: 1.28), 5)
    try expectEqual(acc.nextStep(direction: -1, isRepeat: false, now: 1.40), 1)
}

runTest("长按 repeat 节流并从 ±2 升档至 ±5") {
    var acc = VolumeStepAccelerator()
    var steps: [Int] = []
    if let first = acc.nextStep(direction: 1, isRepeat: false, now: 10.0) {
        steps.append(first)
    }
    for i in 0..<15 {
        let t = 10.5 + Double(i) * 0.033
        if let step = acc.nextStep(direction: 1, isRepeat: true, now: t) {
            steps.append(step)
        }
    }
    try expectEqual(steps, [1, 2, 2, 5, 5, 5])
}

// MARK: - 4. VolumeKeyPolicy

print("VolumeKeyPolicy:")
runTest("离线或关闭开关时直接放行给系统") {
    var policy = VolumeKeyPolicy()
    let down = VolumeKeyEvent(keyCode: VolumeKeyEvent.keySoundUp, state: .down, isRepeat: false, modifiers: [])
    let up = VolumeKeyEvent(keyCode: VolumeKeyEvent.keySoundUp, state: .up, isRepeat: false, modifiers: [])
    try expectEqual(policy.decide(event: down, shouldCapture: false), .passThrough)
    try expectEqual(policy.decide(event: up, shouldCapture: false), .passThrough)
}

runTest("在线时成对消费音量与静音键，且静音忽略 repeat") {
    var policy = VolumeKeyPolicy()
    let upDown = VolumeKeyEvent(keyCode: VolumeKeyEvent.keySoundUp, state: .down, isRepeat: false, modifiers: [])
    let upUp = VolumeKeyEvent(keyCode: VolumeKeyEvent.keySoundUp, state: .up, isRepeat: false, modifiers: [])
    try expectEqual(policy.decide(event: upDown, shouldCapture: true), .consume(.volumeUp(isRepeat: false)))
    try expectEqual(policy.decide(event: upUp, shouldCapture: true), .consume(nil))

    let muteDown = VolumeKeyEvent(keyCode: VolumeKeyEvent.keyMute, state: .down, isRepeat: false, modifiers: [])
    let muteRepeat = VolumeKeyEvent(keyCode: VolumeKeyEvent.keyMute, state: .down, isRepeat: true, modifiers: [])
    let muteUp = VolumeKeyEvent(keyCode: VolumeKeyEvent.keyMute, state: .up, isRepeat: false, modifiers: [])
    try expectEqual(policy.decide(event: muteDown, shouldCapture: true), .consume(.mute))
    try expectEqual(policy.decide(event: muteRepeat, shouldCapture: true), .consume(nil))
    try expectEqual(policy.decide(event: muteUp, shouldCapture: true), .consume(nil))
}

runTest("按住 Option 剥离标志透传系统音量，松开 Option 后 keyUp 仍配对剥离") {
    var policy = VolumeKeyPolicy()
    let down = VolumeKeyEvent(keyCode: VolumeKeyEvent.keySoundDown, state: .down, isRepeat: false, modifiers: [.option])
    let upWithoutOption = VolumeKeyEvent(keyCode: VolumeKeyEvent.keySoundDown, state: .up, isRepeat: false, modifiers: [])
    try expectEqual(policy.decide(event: down, shouldCapture: true), .passThroughStrippingOption)
    try expectEqual(policy.decide(event: upWithoutOption, shouldCapture: true), .passThroughStrippingOption)
}

runTest("Shift+Option、Command、Control 组合键原样放行") {
    var policy = VolumeKeyPolicy()
    for mods: VolumeKeyModifiers in [[.shift, .option], [.command], [.control]] {
        let down = VolumeKeyEvent(keyCode: VolumeKeyEvent.keySoundUp, state: .down, isRepeat: false, modifiers: mods)
        try expectEqual(policy.decide(event: down, shouldCapture: true), .passThrough)
    }
}

runTest("按键途中设备掉线，仍正确吞掉匹配的 keyUp 避免泄漏") {
    var policy = VolumeKeyPolicy()
    let down = VolumeKeyEvent(keyCode: VolumeKeyEvent.keySoundUp, state: .down, isRepeat: false, modifiers: [])
    let up = VolumeKeyEvent(keyCode: VolumeKeyEvent.keySoundUp, state: .up, isRepeat: false, modifiers: [])
    try expectEqual(policy.decide(event: down, shouldCapture: true), .consume(.volumeUp(isRepeat: false)))
    try expectEqual(policy.decide(event: up, shouldCapture: false), .consume(nil))
}

runTest("非音量媒体键原样放行") {
    var policy = VolumeKeyPolicy()
    let brightnessUp = VolumeKeyEvent(keyCode: 2, state: .down, isRepeat: false, modifiers: [])
    try expectEqual(policy.decide(event: brightnessUp, shouldCapture: true), .passThrough)
}

// MARK: - 5. VolumeSyncQueue

print("VolumeSyncQueue:")
runTest("纯停手防抖：持续连按期间不发中间值，停手后一步到位直写最终目标") {
    let lock = NSLock()
    var directWrites: [Int] = []
    var queryCount = 0
    let settled = DispatchSemaphore(value: 0)
    var settledValue: Int? = -999

    let backend = VolumeSyncBackend(
        setDirect: { target in
            lock.lock(); directWrites.append(target); lock.unlock()
        },
        queryVolume: {
            lock.lock()
            queryCount += 1
            let latest = directWrites.last ?? 0
            lock.unlock()
            return (latest, 100)
        },
        stepByKeyEvent: { _ in },
        sleep: { Thread.sleep(forTimeInterval: $0) }
    )
    let timing = VolumeSyncTiming(verifyAttempts: 3, verifyWaitStep: 0.002, verifyWaitStepsPerAttempt: 3, fallbackSettleWait: 0.005)
    let cbQueue = DispatchQueue(label: "test.cb.coalesce")
    let queue = VolumeSyncQueue(backend: backend, timing: timing, workerQueue: DispatchQueue(label: "test.worker.coalesce"), callbackQueue: cbQueue)
    queue.onSettled = { corrected in
        settledValue = corrected
        settled.signal()
    }

    // 模拟 5 次持续连按（每次间隔 20ms，远小于 150ms 防抖窗口），期间应一次都不发
    for value in [9, 11, 13, 15, 20] {
        cbQueue.sync { queue.enqueue(target: value, debounce: 0.15) }
        Thread.sleep(forTimeInterval: 0.02)
    }
    lock.lock()
    let midBurstWrites = directWrites
    lock.unlock()
    try expectEqual(midBurstWrites, [], "should not send intermediate values while still tapping")

    try expect(settled.wait(timeout: .now() + 1.5) == .success, "should settle after stop")
    lock.lock()
    let writes = directWrites
    let queries = queryCount
    lock.unlock()
    try expectEqual(writes, [20], "should send exactly one direct write to final target 20")
    try expectEqual(queries, 1)
    try expectEqual(settledValue, nil)
}

runTest("慢直写回归：app_process 延迟生效时不误触发 keyevent 导致音量二次叠加") {
    let lock = NSLock()
    var deviceVol = 3
    var pendingDirectTarget: Int?
    var queryCount = 0
    var keySteps: [Int] = []
    let settled = DispatchSemaphore(value: 0)
    var settledValue: Int? = -999

    let backend = VolumeSyncBackend(
        setDirect: { target in
            lock.lock(); pendingDirectTarget = target; lock.unlock()
        },
        queryVolume: {
            lock.lock(); defer { lock.unlock() }
            queryCount += 1
            // 确定性模拟设备端 app_process 异步延迟：第 1 次校验时尚未落地（仍为旧值 3），第 2 次校验时已生效
            if queryCount >= 2, let landed = pendingDirectTarget {
                deviceVol = landed
                pendingDirectTarget = nil
            }
            return (deviceVol, 100)
        },
        stepByKeyEvent: { step in
            lock.lock()
            keySteps.append(step)
            deviceVol += step
            lock.unlock()
        },
        sleep: { _ in }
    )
    let timing = VolumeSyncTiming(verifyAttempts: 3, verifyWaitStep: 0.001, verifyWaitStepsPerAttempt: 2, fallbackSettleWait: 0.001)
    let cbQueue = DispatchQueue(label: "test.cb.slowdirect")
    let queue = VolumeSyncQueue(backend: backend, timing: timing, workerQueue: DispatchQueue(label: "test.worker.slowdirect"), callbackQueue: cbQueue)
    queue.onSettled = { corrected in
        settledValue = corrected
        settled.signal()
    }

    cbQueue.sync { queue.enqueue(target: 15, debounce: 0) }
    try expect(settled.wait(timeout: .now() + 1.0) == .success, "should settle after slow VolDirect lands")
    lock.lock()
    let finalVol = deviceVol
    let steps = keySteps
    let queries = queryCount
    lock.unlock()
    try expectEqual(steps, [], "must NOT trigger keyevent fallback while VolDirect is still landing")
    try expectEqual(finalVol, 15, "monitor volume must stay at exact target 15")
    try expectEqual(queries, 2, "should verify twice before matching target")
    try expectEqual(settledValue, nil)
}

runTest("执行中再按键：打断旧校验等待并等待新一轮停手缓冲后只发最终值") {
    let lock = NSLock()
    var directWrites: [Int] = []
    var keySteps: [Int] = []
    let firstStarted = DispatchSemaphore(value: 0)
    let allowFirstFinish = DispatchSemaphore(value: 0)
    let settled = DispatchSemaphore(value: 0)

    let backend = VolumeSyncBackend(
        setDirect: { target in
            lock.lock()
            let isFirst = directWrites.isEmpty
            directWrites.append(target)
            lock.unlock()
            if isFirst {
                firstStarted.signal()
                _ = allowFirstFinish.wait(timeout: .now() + 1.0)
            }
        },
        queryVolume: {
            lock.lock(); defer { lock.unlock() }
            return (directWrites.last ?? 0, 100)
        },
        stepByKeyEvent: { step in
            lock.lock(); keySteps.append(step); lock.unlock()
        },
        sleep: { Thread.sleep(forTimeInterval: $0) }
    )
    let timing = VolumeSyncTiming(verifyAttempts: 3, verifyWaitStep: 0.002, verifyWaitStepsPerAttempt: 3, fallbackSettleWait: 0.005)
    let cbQueue = DispatchQueue(label: "test.cb.inflight")
    let queue = VolumeSyncQueue(backend: backend, timing: timing, workerQueue: DispatchQueue(label: "test.worker.inflight"), callbackQueue: cbQueue)
    queue.onSettled = { _ in settled.signal() }

    cbQueue.sync { queue.enqueue(target: 20, debounce: 0) }
    try expect(firstStarted.wait(timeout: .now() + 1.0) == .success, "first write should start")

    // 第一笔执行期间继续连按 3 次，应只等新一轮停手缓冲结束后发最终 45
    cbQueue.sync {
        queue.enqueue(target: 25, debounce: 0.05)
        queue.enqueue(target: 35, debounce: 0.05)
        queue.enqueue(target: 45, debounce: 0.05)
    }
    allowFirstFinish.signal()

    try expect(settled.wait(timeout: .now() + 1.0) == .success, "should settle after chasing latest")
    lock.lock()
    let writes = directWrites
    let steps = keySteps
    lock.unlock()
    try expectEqual(writes, [20, 45], "should skip intermediate values 25 and 35")
    try expectEqual(steps, [], "should not trigger fallback for superseded write")
}

runTest("多轮校验后直写仍未生效时自动走 keyevent 回退并回传真实校准值") {
    let lock = NSLock()
    var deviceVol = 10
    var keySteps: [Int] = []
    let settled = DispatchSemaphore(value: 0)
    var settledValue: Int?

    let backend = VolumeSyncBackend(
        setDirect: { _ in
            // 模拟 VolDirect 彻底未生效，deviceVol 保持不变
        },
        queryVolume: {
            lock.lock(); defer { lock.unlock() }
            return (deviceVol, 100)
        },
        stepByKeyEvent: { step in
            lock.lock()
            keySteps.append(step)
            deviceVol += step - 1 // 模拟设备端实际少步进 1 格，检验回传校准值
            lock.unlock()
        },
        sleep: { Thread.sleep(forTimeInterval: $0) }
    )
    let timing = VolumeSyncTiming(verifyAttempts: 2, verifyWaitStep: 0.002, verifyWaitStepsPerAttempt: 2, fallbackSettleWait: 0.005)
    let cbQueue = DispatchQueue(label: "test.cb.fallback")
    let queue = VolumeSyncQueue(backend: backend, timing: timing, workerQueue: DispatchQueue(label: "test.worker.fallback"), callbackQueue: cbQueue)
    queue.onSettled = { corrected in
        settledValue = corrected
        settled.signal()
    }

    cbQueue.sync { queue.enqueue(target: 18, debounce: 0) }
    try expect(settled.wait(timeout: .now() + 1.0) == .success, "fallback should settle")
    try expectEqual(keySteps, [8], "fallback should send delta +8")
    try expectEqual(settledValue, 17, "should report actual verified volume back to state")
}

print("BleProtocol:")
runTest("编码七条命令，以单个换行符收尾") {
    let commands: [(BleProtocol.Command, String)] = [
        (.auth("令牌 ' \""), "AUTH 令牌 ' \"\n"),
        (.state, "STATE\n"), (.source(29), "SOURCE 29\n"), (.volume(0), "VOLUME 0\n"),
        (.mute, "MUTE\n"), (.backlight(100), "BACKLIGHT 100\n"), (.ping, "PING\n"),
    ]
    for (command, expected) in commands {
        try expectEqual(try command.encode(), Data(expected.utf8))
    }
}

runTest("拒绝多行 Token、无效输入和长度达到 120 字节的命令") {
    let maximumToken = "令" + String(repeating: "x", count: 110)
    try expectEqual(try BleProtocol.Command.auth(maximumToken).encode().count, 119)
    for command in [BleProtocol.Command.auth(maximumToken + "x"), .auth(""), .auth("bad\nSTATE"),
                    .auth("bad\r"), .source(25), .volume(101), .backlight(-1), .backlight(101)] {
        try expect((try? command.encode()) == nil, "invalid command should be rejected")
    }
}

runTest("通知拆包支持 UTF-8 跨包、连续多行和未完成行") {
    var buffer = BleProtocol.LineBuffer()
    let first = Data(#"{"ok":false,"cmd":"AUTH","err":"令牌"}"#.utf8)
    let second = Data(#"{"ok":true,"cmd":"PING"}"#.utf8)
    let split = first.firstIndex(where: { $0 >= 128 })! + 1
    try expectEqual(try buffer.append(first.prefix(split)), [])
    try expectEqual(try buffer.append(first.suffix(from: split) + Data([10]) + second + Data([10, 123])),
                    [first, second])
    try expectEqual(try buffer.append(Data([125, 10])), [Data("{}".utf8)])
    try expect((try? buffer.append(Data(repeating: 65, count: 513))) == nil, "oversized line")
    try expectEqual(try buffer.append(second + Data([10])), [second])
}

runTest("解析完整状态与鉴权失败，拒绝不合协议的应答") {
    let state = try BleProtocol.Response.decode(Data(
        #"{"ok":true,"cmd":"STATE","source":29,"volume":24,"volumeMax":100,"muted":false,"backlight":65}"#.utf8
    ))
    try expectEqual(state.cmd, .state)
    try expectEqual(state.source, 29)
    try expectEqual(state.volume, 24)
    try expectEqual(state.volumeMax, 100)
    try expectEqual(state.muted, false)
    try expectEqual(state.backlight, 65)
    let denied = try BleProtocol.Response.decode(Data(#"{"ok":false,"cmd":"AUTH","err":"unauthorized"}"#.utf8))
    try expectEqual(denied.ok, false)
    try expectEqual(denied.err, "unauthorized")
    let limited = try BleProtocol.Response.decode(Data(#"{"ok":false,"cmd":"AUTH","err":"rate_limited"}"#.utf8))
    try expectEqual(limited.ok, false)
    try expectEqual(limited.err, BleProtocol.rateLimitedError)
    for malformed in [#"{"ok":true,"cmd":"SHELL"}"#, #"{"ok":false,"cmd":"AUTH"}"#,
                      #"{"ok":true,"cmd":"STATE","volume":101}"#, #"[1,2,3]"#] {
        try expect((try? BleProtocol.Response.decode(Data(malformed.utf8))) == nil, "invalid response")
    }
}

runTest("蓝牙音量队列使用指令应答校准，取消时丢弃尚未发送的值") {
    let callbacks = DispatchQueue(label: "test.cb.ble-volume")
    let settled = DispatchSemaphore(value: 0)
    var writes: [Int] = []
    var reply: ((Int?) -> Void)?
    var corrected: Int?
    let queue = VolumeSyncQueue(writeVerified: { target, done in
        writes.append(target)
        reply = done
    }, callbackQueue: callbacks)
    queue.onSettled = { value in
        corrected = value
        settled.signal()
    }
    try callbacks.sync {
        queue.enqueue(target: 20, debounce: 0)
        queue.enqueue(target: 23, debounce: 0)
        queue.enqueue(target: 26, debounce: 0)
        try expectEqual(writes, [20])
        reply?(20)
        try expectEqual(writes, [20, 26])
        reply?(25)
    }
    try expect(settled.wait(timeout: .now() + 1) == .success, "latest write should settle")
    try callbacks.sync {
        try expectEqual(corrected, 25)
        queue.enqueue(target: 27, debounce: 0.01)
        queue.cancel()
        try expect(!queue.isBusy, "cancel should clear pending writes")
    }
}

// MARK: - 6. 多显示器配置、迁移、设备短 ID 与双通道路由

print("MultiMonitor & TransportRouter:")
runTest("规范化与格式化 8 位十六进制设备短 ID") {
    try expectEqual(Config.normalizeDeviceId("a3f9-1c02"), "A3F91C02")
    try expectEqual(Config.normalizeDeviceId(" 00ab:cdEF "), "00ABCDEF")
    try expectEqual(Config.normalizeDeviceId("short"), nil)
    try expectEqual(Config.normalizeDeviceId("ZZZZ1234"), nil)
    try expectEqual(Config.formatDeviceId("A3F91C02"), "A3F9-1C02")
    try expectEqual(BleProtocol.decodeDeviceId(Data([0xA3, 0xF9, 0x1C, 0x02])), "A3F91C02")
    try expectEqual(BleProtocol.decodeDeviceId(Data([0x01, 0x02])), nil)
}

runTest("解析携带 deviceId 的 AUTH/STATE 应答并拒绝非法 deviceId") {
    let auth = try BleProtocol.Response.decode(Data(
        #"{"ok":true,"cmd":"AUTH","deviceId":"A3F91C02"}"#.utf8
    ))
    try expectEqual(auth.deviceId, "A3F91C02")
    try expect(
        (try? BleProtocol.Response.decode(Data(#"{"ok":true,"cmd":"AUTH","deviceId":"not-hex"}"#.utf8))) == nil,
        "invalid deviceId should be rejected"
    )
}

runTest("解析 adb devices 输出的网络设备列表") {
    let sample = """
    List of devices attached
    192.168.3.160:5555\tdevice
    192.168.3.161:5555\toffline
    emulator-5554\tdevice
    10.0.0.12:5555\tdevice
    """
    try expectEqual(Adb.parseConnectedDevices(sample), ["192.168.3.160:5555", "10.0.0.12:5555"])
}

runTest("诊断 ADB 失败原因：准确识别 macOS 本地网络拦截、未授权与拒绝连接") {
    let ln = Adb.diagnoseFailure(
        connectOutput: "failed to connect to '192.168.3.160:5555': No route to host",
        stateOutput: "error: device '192.168.3.160:5555' not found"
    )
    try expectEqual(ln.needsLocalNetwork, true)
    try expect(ln.detail.contains("本地网络"), "should mention local network permission")

    let unauth = Adb.diagnoseFailure(connectOutput: "connected to 192.168.3.160:5555", stateOutput: "error: device unauthorized.")
    try expectEqual(unauth.needsLocalNetwork, false)
    try expect(unauth.detail.contains("授权"), "should mention authorization")

    let refused = Adb.diagnoseFailure(connectOutput: "failed to connect to '192.168.3.160:5555': Connection refused", stateOutput: "")
    try expectEqual(refused.needsLocalNetwork, false)
    try expect(refused.detail.contains("拒绝"), "should mention refused")
}

runTest("全新安装无配置返回空列表（触发引导），旧版单设备配置自动无损迁移") {
    let freshSuite = "com.wuhan.monitorswitch.test.fresh.\(UUID().uuidString)"
    let freshDefaults = UserDefaults(suiteName: freshSuite)!
    defer { freshDefaults.removePersistentDomain(forName: freshSuite) }
    try expectEqual(Config.loadMonitors(from: freshDefaults), [])
    try expectEqual(Config.isOnboardingCompleted(in: freshDefaults), false)

    let legacySuite = "com.wuhan.monitorswitch.test.legacy.\(UUID().uuidString)"
    let legacyDefaults = UserDefaults(suiteName: legacySuite)!
    defer { legacyDefaults.removePersistentDomain(forName: legacySuite) }
    legacyDefaults.set("192.168.1.88", forKey: Config.legacyDeviceAddressKey)
    legacyDefaults.set("bluetooth", forKey: Config.legacyConnectionModeKey)
    legacyDefaults.set("CustomTok", forKey: Config.legacyBleTokenKey)

    let migrated = Config.loadMonitors(from: legacyDefaults)
    try expectEqual(migrated.count, 1)
    try expectEqual(migrated[0].hasBluetooth, true)
    try expectEqual(migrated[0].bluetooth.token, "CustomTok")
    try expectEqual(migrated[0].hasAdb, true)
    try expectEqual(migrated[0].adb.normalizedAddress, "192.168.1.88:5555")
    try expectEqual(Config.isOnboardingCompleted(in: legacyDefaults), true)
}

runTest("旧配置域 com.wuhan.monitorswitch 无损自动迁移至新域（显示器/Token/快捷键/偏好零丢失且不覆盖已有新值）") {
    let oldSuite = "com.wuhan.monitorswitch.test.oldDomain.\(UUID().uuidString)"
    let newSuite = "com.midisplay.app.test.newDomain.\(UUID().uuidString)"
    let oldDefaults = UserDefaults(suiteName: oldSuite)!
    let newDefaults = UserDefaults(suiteName: newSuite)!
    defer {
        oldDefaults.removePersistentDomain(forName: oldSuite)
        newDefaults.removePersistentDomain(forName: newSuite)
    }

    let mon = MonitorProfile(
        name: "书房主屏 160Hz",
        bluetooth: BluetoothConfig(enabled: true, token: "98765432", deviceId: "AA11-BB22"),
        adb: AdbConfig(enabled: true, address: "192.168.3.160:5555")
    )
    Config.saveMonitors([mon], to: oldDefaults)
    Config.setOnboardingCompleted(true, in: oldDefaults)
    oldDefaults.set(false, forKey: PermissionManager.captureVolumeKeysDefaultsKey)
    oldDefaults.set(true, forKey: InputHotkeyStore.syncPanelKey)
    oldDefaults.set("unrelated.value", forKey: "SomeOtherApp.key")

    // 新域预先写入某键，验证迁移绝不覆盖新域已有值
    newDefaults.set(false, forKey: InputHotkeyStore.syncPanelKey)

    let didMigrate = Config.migrateLegacyDomainIfNeeded(to: newDefaults, from: oldDefaults, domainName: oldSuite)
    try expectEqual(didMigrate, true)
    try expectEqual(Config.loadMonitors(from: newDefaults), [mon])
    try expectEqual(Config.isOnboardingCompleted(in: newDefaults), true)
    try expectEqual(newDefaults.object(forKey: PermissionManager.captureVolumeKeysDefaultsKey) as? Bool, false)
    try expectEqual(newDefaults.bool(forKey: InputHotkeyStore.syncPanelKey), false) // 保留新域已有值
    try expect(newDefaults.object(forKey: "SomeOtherApp.key") == nil, "不迁入非 MonitorSwitch 前缀的无关键值")

    // 幂等校验：再次调用不会重复迁移
    let secondCall = Config.migrateLegacyDomainIfNeeded(to: newDefaults, from: oldDefaults, domainName: oldSuite)
    try expectEqual(secondCall, false)
}

runTest("多显示器配置保存与读取往返一致") {
    let suite = "com.wuhan.monitorswitch.test.multi.\(UUID().uuidString)"
    let defaults = UserDefaults(suiteName: suite)!
    defer { defaults.removePersistentDomain(forName: suite) }

    let left = MonitorProfile(
        name: "左屏",
        bluetooth: BluetoothConfig(enabled: true, token: "TokL", deviceId: "AA11-BB22"),
        adb: AdbConfig(enabled: true, address: "192.168.3.160:5555")
    )
    let right = MonitorProfile(
        name: "右屏",
        bluetooth: BluetoothConfig(enabled: false),
        adb: AdbConfig(enabled: true, address: "192.168.3.161:5555")
    )
    Config.saveMonitors([left, right], to: defaults)
    let loaded = Config.loadMonitors(from: defaults)
    try expectEqual(loaded, [left, right])
    try expectEqual(loaded[0].hasDualTransport, true)
    try expectEqual(loaded[1].hasDualTransport, false)
}

runTest("双通道路由：按实测最低延迟择优，主通道失败即时故障转移至备用通道") {
    let fastBle = TransportHealth(configured: true, online: true, latencyMs: 24)
    let slowAdb = TransportHealth(configured: true, online: true, latencyMs: 180)
    let sel1 = TransportRouter.select(bluetooth: fastBle, adb: slowAdb)
    try expectEqual(sel1.primary, .bluetooth)
    try expectEqual(sel1.standbyOnline, .adb)
    try expectEqual(sel1.configuredBackup, .adb)

    // 如果 ADB 延迟更低，优先走 ADB
    let slowBle = TransportHealth(configured: true, online: true, latencyMs: 90)
    let fastAdb = TransportHealth(configured: true, online: true, latencyMs: 35)
    let sel2 = TransportRouter.select(bluetooth: slowBle, adb: fastAdb)
    try expectEqual(sel2.primary, .adb)
    try expectEqual(sel2.standbyOnline, .bluetooth)

    // 延迟相同时默认优先蓝牙（免子进程开销）
    let tiedBle = TransportHealth(configured: true, online: true, latencyMs: 40)
    let tiedAdb = TransportHealth(configured: true, online: true, latencyMs: 40)
    try expectEqual(TransportRouter.select(bluetooth: tiedBle, adb: tiedAdb).primary, .bluetooth)

    // 主通道下发失败时立即切到在线热备通道
    let failover = TransportRouter.select(bluetooth: fastBle, adb: slowAdb, failedPrimary: .bluetooth)
    try expectEqual(failover.primary, .adb)
    try expectEqual(failover.standbyOnline, nil)
    try expectEqual(failover.configuredBackup, .bluetooth)

    // 蓝牙掉线时自动回退 ADB
    let offlineBle = TransportHealth(configured: true, online: false, latencyMs: nil)
    let fallback = TransportRouter.select(bluetooth: offlineBle, adb: slowAdb)
    try expectEqual(fallback.primary, .adb)
    try expectEqual(fallback.configuredBackup, .bluetooth)

    // 两者均离线
    let offlineAdb = TransportHealth(configured: true, online: false, latencyMs: nil)
    let none = TransportRouter.select(bluetooth: offlineBle, adb: offlineAdb)
    try expectEqual(none.primary, nil)
    try expectEqual(none.isOnline, false)
}

print("DisplayPowerPolicy:")
runTest("防全黑保护：至少保留 1 台开启的显示器，多屏时允许单独关闭外接或内置屏") {
    let builtin = SystemDisplayInfo(id: 1, name: "内置显示器", isBuiltin: true, isActive: true, isOnline: true, isMain: false, width: 3024, height: 1964)
    let ext1 = SystemDisplayInfo(id: 2, name: "Mi Monitor (1)", isBuiltin: false, isActive: true, isOnline: true, isMain: true, width: 2560, height: 1440)
    let ext2Off = SystemDisplayInfo(id: 3, name: "Mi Monitor (2)", isBuiltin: false, isActive: false, isOnline: true, isMain: false, width: 0, height: 0)

    // 两台激活时，内置和外接都可以关闭
    try expectEqual(DisplayPowerPolicy.canDisable(displayId: 1, among: [builtin, ext1, ext2Off]), true)
    try expectEqual(DisplayPowerPolicy.canDisable(displayId: 2, among: [builtin, ext1, ext2Off]), true)
    // 已关闭的屏幕不可再次关闭
    try expectEqual(DisplayPowerPolicy.canDisable(displayId: 3, among: [builtin, ext1, ext2Off]), false)

    // 只剩 1 台激活屏幕时，禁止关闭最后一台
    let builtinOff = SystemDisplayInfo(id: 1, name: "内置显示器", isBuiltin: true, isActive: false, isOnline: false, isMain: false, width: 0, height: 0)
    try expectEqual(DisplayPowerPolicy.canDisable(displayId: 2, among: [builtinOff, ext1, ext2Off]), false)
}

runTest("显示器排序稳定：内置屏优先，其后主屏与外接屏按 ID 排序") {
    let d1 = SystemDisplayInfo(id: 3, name: "外接 B", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 1440, height: 2560)
    let d2 = SystemDisplayInfo(id: 2, name: "主屏 A", isBuiltin: false, isActive: true, isOnline: true, isMain: true, width: 2560, height: 1440)
    let d3 = SystemDisplayInfo(id: 1, name: "内置显示器", isBuiltin: true, isActive: false, isOnline: false, isMain: false, width: 0, height: 0)
    try expectEqual(DisplayPowerPolicy.sorted([d1, d2, d3]).map(\.id), [1, 2, 3])
}

runTest("幽灵离线端口过滤：过滤未插线外接空槽位与合盖内置屏，保留在线、开盖内屏及本应用软关闭屏") {
    // 1. 正常活跃/在线外接屏保留
    try expectEqual(
        DisplayPowerPolicy.shouldIncludeDisplay(
            isBuiltin: false, isActive: true, isOnline: true, isTrackedDisabled: false, isClamshellClosed: false
        ),
        true
    )
    // 2. Mac mini 等设备的未插线空外接端口（!active && !online && !builtin && !tracked）必须过滤
    try expectEqual(
        DisplayPowerPolicy.shouldIncludeDisplay(
            isBuiltin: false, isActive: false, isOnline: false, isTrackedDisabled: false, isClamshellClosed: false
        ),
        false
    )
    // 3. 本应用软关闭的外接屏即便 !online 也必须保留以便重新开启
    try expectEqual(
        DisplayPowerPolicy.shouldIncludeDisplay(
            isBuiltin: false, isActive: false, isOnline: false, isTrackedDisabled: true, isClamshellClosed: false
        ),
        true
    )
    // 4. MacBook 开盖时被软关闭（含外部工具关闭）的内置屏保留，支持恢复与防全黑自愈
    try expectEqual(
        DisplayPowerPolicy.shouldIncludeDisplay(
            isBuiltin: true, isActive: false, isOnline: false, isTrackedDisabled: false, isClamshellClosed: false
        ),
        true
    )
    // 5. MacBook 合盖时非本应用软关闭的内置屏过滤，避免无效关闭提示
    try expectEqual(
        DisplayPowerPolicy.shouldIncludeDisplay(
            isBuiltin: true, isActive: false, isOnline: false, isTrackedDisabled: false, isClamshellClosed: true
        ),
        false
    )
    // 6. 合盖前由本应用软关闭并落盘记录的内置屏仍保留，避免丢失恢复记录
    try expectEqual(
        DisplayPowerPolicy.shouldIncludeDisplay(
            isBuiltin: true, isActive: false, isOnline: false, isTrackedDisabled: true, isClamshellClosed: true
        ),
        true
    )
}

runTest("防全黑自动恢复：仅拔掉 1 台外接屏仍剩活跃外接屏时保持内屏禁用") {
    let builtinOff = SystemDisplayInfo(id: 1, name: "内置显示器", isBuiltin: true, isActive: false, isOnline: false, isMain: false, width: 0, height: 0)
    let extRemaining = SystemDisplayInfo(id: 2, name: "Mi Monitor (1)", isBuiltin: false, isActive: true, isOnline: true, isMain: true, width: 2560, height: 1440)
    let displays = [builtinOff, extRemaining]

    try expectEqual(DisplayPowerPolicy.shouldAutoRecoverHeadless(displays: displays, isTopologyRebuildBusy: false), false)
    try expectEqual(DisplayPowerPolicy.headlessRecoveryTargets(displays: displays, trackedDisabledIds: [1]), [])
    try expectEqual(DisplayPowerPolicy.headlessRecoveryTargets(displays: displays, trackedDisabledIds: []), [])
}

runTest("防全黑自动恢复：双外接全拔后 0 台活跃屏幕，无论是否有 trackedDisabledIds 均恢复内置屏") {
    let builtinOff = SystemDisplayInfo(id: 1, name: "内置显示器", isBuiltin: true, isActive: false, isOnline: false, isMain: false, width: 0, height: 0)
    let displays = [builtinOff]

    try expectEqual(DisplayPowerPolicy.shouldAutoRecoverHeadless(displays: displays, isTopologyRebuildBusy: false), true)
    try expectEqual(DisplayPowerPolicy.headlessRecoveryTargets(displays: displays, trackedDisabledIds: [1]), [1])
    try expectEqual(DisplayPowerPolicy.headlessRecoveryTargets(displays: displays, trackedDisabledIds: []), [1])
    // 空屏幕列表不触发误恢复
    try expectEqual(DisplayPowerPolicy.shouldAutoRecoverHeadless(displays: [], isTopologyRebuildBusy: false), false)
}

runTest("防全黑自动恢复：手动拓扑重建期间绝不误开内屏，结束后若仍 0 活跃屏则自动恢复") {
    let builtinOff = SystemDisplayInfo(id: 1, name: "内置显示器", isBuiltin: true, isActive: false, isOnline: false, isMain: false, width: 0, height: 0)
    let displays = [builtinOff]

    try expectEqual(DisplayPowerPolicy.shouldAutoRecoverHeadless(displays: displays, isTopologyRebuildBusy: true), false)
    try expectEqual(DisplayPowerPolicy.shouldAutoRecoverHeadless(displays: displays, isTopologyRebuildBusy: false), true)
}

runTest("防全黑自动恢复目标排序：内置屏最优先、其次在线已记录软关闭物理屏、再次其他在线物理屏、最后离线已记录物理屏且排除虚拟屏与重复") {
    let extTrackedOffline = SystemDisplayInfo(id: 4, name: "Mi Monitor (2)", isBuiltin: false, isActive: false, isOnline: false, isMain: false, width: 0, height: 0)
    let extOnlineUntracked = SystemDisplayInfo(id: 3, name: "Mi Monitor (1)", isBuiltin: false, isActive: false, isOnline: true, isMain: false, width: 0, height: 0)
    let extTrackedOnline = SystemDisplayInfo(id: 2, name: "Mi Monitor (0)", isBuiltin: false, isActive: false, isOnline: true, isMain: false, width: 0, height: 0)
    let builtinOff = SystemDisplayInfo(id: 1, name: "内置显示器", isBuiltin: true, isActive: false, isOnline: true, isMain: false, width: 0, height: 0)
    let virtualOff = SystemDisplayInfo(id: 5, name: "Virtual Dummy", isBuiltin: false, isActive: false, isOnline: true, isMain: false, width: 0, height: 0, isVirtual: true)
    let airPlayOff = SystemDisplayInfo(id: 6, name: "iPad Sidecar", isBuiltin: false, isActive: false, isOnline: true, isMain: false, width: 0, height: 0, isAirPlay: true)
    let displays = [extTrackedOffline, extOnlineUntracked, extTrackedOnline, builtinOff, virtualOff, airPlayOff]

    // trackedDisabledIds 包含内置屏 1、在线外接 2、离线外接 4、虚拟屏 5、AirPlay 6 以及不存在的陈旧 ID 99
    // 在线物理屏（2、3）优先于已离线外接屏（4），且虚拟屏与 AirPlay 绝不进入恢复目标
    let targets = DisplayPowerPolicy.headlessRecoveryTargets(
        displays: displays,
        trackedDisabledIds: [99, 6, 5, 4, 1, 2]
    )
    try expectEqual(targets, [1, 2, 3, 4])
}

runTest("物理/虚拟显示器识别 classifyDisplayFlags：区分内置屏、真实物理外接屏、虚拟占位屏、DFR 与 AirPlay/Sidecar") {
    // 1. 内置屏永远识别为物理屏（即使传入异常标志）
    let builtinFlags = DisplayPowerPolicy.classifyDisplayFlags(
        isBuiltin: true,
        isVirtualDeviceFlag: true,
        isAirPlayFlag: true,
        isDfrFlag: true,
        hasIODisplayLocation: false,
        vendorId: 0x756e6b6e,
        modelId: 0x76697274
    )
    try expectEqual(builtinFlags.isVirtual, false)
    try expectEqual(builtinFlags.isAirPlay, false)

    // 2. 真实物理外接屏
    let realExtFlags = DisplayPowerPolicy.classifyDisplayFlags(
        isBuiltin: false,
        isVirtualDeviceFlag: false,
        isAirPlayFlag: false,
        isDfrFlag: false,
        hasIODisplayLocation: true,
        vendorId: 0x61a9,
        modelId: 0x27b2
    )
    try expectEqual(realExtFlags.isVirtual, false)
    try expectEqual(realExtFlags.isAirPlay, false)

    // 3. WindowServer 占位屏（vendorId='unkn' 或 modelId='virt'）
    let unknVendorFlags = DisplayPowerPolicy.classifyDisplayFlags(
        isBuiltin: false,
        isVirtualDeviceFlag: false,
        isAirPlayFlag: false,
        isDfrFlag: false,
        hasIODisplayLocation: true,
        vendorId: 0x756e6b6e,
        modelId: 0x1234
    )
    try expectEqual(unknVendorFlags.isVirtual, true)
    try expectEqual(unknVendorFlags.isAirPlay, false)

    let virtModelFlags = DisplayPowerPolicy.classifyDisplayFlags(
        isBuiltin: false,
        isVirtualDeviceFlag: false,
        isAirPlayFlag: false,
        isDfrFlag: false,
        hasIODisplayLocation: true,
        vendorId: 0x1234,
        modelId: 0x76697274
    )
    try expectEqual(virtModelFlags.isVirtual, true)
    try expectEqual(virtModelFlags.isAirPlay, false)

    // 4a. DisplayLink 等带真实第三方 EDID 的外接屏（即使 kCGDisplayIsVirtualDevice == true 仍为物理外接屏）
    let displayLinkFlags = DisplayPowerPolicy.classifyDisplayFlags(
        isBuiltin: false,
        isVirtualDeviceFlag: true,
        isAirPlayFlag: false,
        isDfrFlag: false,
        hasIODisplayLocation: true,
        vendorId: 0x61a9,
        modelId: 0x27b2
    )
    try expectEqual(displayLinkFlags.isVirtual, false)
    try expectEqual(displayLinkFlags.isAirPlay, false)

    // 4b. 有线 Sidecar / Apple 虚拟屏（vendorId == 0x610 且 kCGDisplayIsVirtualDevice == true）
    let appleVirtualFlags = DisplayPowerPolicy.classifyDisplayFlags(
        isBuiltin: false,
        isVirtualDeviceFlag: true,
        isAirPlayFlag: false,
        isDfrFlag: false,
        hasIODisplayLocation: true,
        vendorId: 0x610,
        modelId: 0x1234
    )
    try expectEqual(appleVirtualFlags.isVirtual, true)
    try expectEqual(appleVirtualFlags.isAirPlay, false)

    // 4c. BetterDisplay 无厂商虚拟屏（vendorId == 0, modelId == 0 且 kCGDisplayIsVirtualDevice == true）
    let betterDisplayVirtualFlags = DisplayPowerPolicy.classifyDisplayFlags(
        isBuiltin: false,
        isVirtualDeviceFlag: true,
        isAirPlayFlag: false,
        isDfrFlag: false,
        hasIODisplayLocation: true,
        vendorId: 0,
        modelId: 0
    )
    try expectEqual(betterDisplayVirtualFlags.isVirtual, true)
    try expectEqual(betterDisplayVirtualFlags.isAirPlay, false)

    // 5. kCGDisplayIsAirPlay == true（无 IODisplayLocation 且 vendor/model 为 0 时不误标为 isVirtual）
    let airPlayFlags = DisplayPowerPolicy.classifyDisplayFlags(
        isBuiltin: false,
        isVirtualDeviceFlag: false,
        isAirPlayFlag: true,
        isDfrFlag: false,
        hasIODisplayLocation: false,
        vendorId: 0,
        modelId: 0
    )
    try expectEqual(airPlayFlags.isVirtual, false)
    try expectEqual(airPlayFlags.isAirPlay, true)

    // 6. kCGDisplayIsDFR == true
    let dfrFlags = DisplayPowerPolicy.classifyDisplayFlags(
        isBuiltin: false,
        isVirtualDeviceFlag: false,
        isAirPlayFlag: false,
        isDfrFlag: true,
        hasIODisplayLocation: true,
        vendorId: 0x0610,
        modelId: 0x0001
    )
    try expectEqual(dfrFlags.isVirtual, true)
    try expectEqual(dfrFlags.isAirPlay, false)

    // 7. 无 IODisplayLocation 且 vendorId/modelId 全 0 的虚拟屏
    let headlessZeroFlags = DisplayPowerPolicy.classifyDisplayFlags(
        isBuiltin: false,
        isVirtualDeviceFlag: false,
        isAirPlayFlag: false,
        isDfrFlag: false,
        hasIODisplayLocation: false,
        vendorId: 0,
        modelId: 0
    )
    try expectEqual(headlessZeroFlags.isVirtual, true)
    try expectEqual(headlessZeroFlags.isAirPlay, false)

    // SystemDisplayInfo 物理属性计算校验
    let builtinInfo = SystemDisplayInfo(id: 1, name: "内置显示器", isBuiltin: true, isActive: true, isOnline: true, isMain: false, width: 3024, height: 1964, isVirtual: true, isAirPlay: true)
    let physExtInfo = SystemDisplayInfo(id: 2, name: "Mi Monitor", isBuiltin: false, isActive: true, isOnline: true, isMain: true, width: 2560, height: 1440, vendorId: 0x61a9, modelId: 0x27b2)
    let virtInfo = SystemDisplayInfo(id: 3, name: "Virtual", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 1920, height: 1080, isVirtual: true)
    let airPlayInfo = SystemDisplayInfo(id: 4, name: "iPad", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 2048, height: 1536, isAirPlay: true)
    try expectEqual(builtinInfo.isPhysical, true)
    try expectEqual(builtinInfo.isPhysicalExternal, false)
    try expectEqual(physExtInfo.isPhysical, true)
    try expectEqual(physExtInfo.isPhysicalExternal, true)
    try expectEqual(virtInfo.isPhysical, false)
    try expectEqual(virtInfo.isPhysicalExternal, false)
    try expectEqual(airPlayInfo.isPhysical, false)
    try expectEqual(airPlayInfo.isPhysicalExternal, false)
}

runTest("DisplayLink 真实外接屏不误判为虚拟屏，允许关闭内屏且不误触自动恢复；有线 Sidecar 与 BetterDisplay 虚拟屏仍触发恢复") {
    // 1. DisplayLink 真实外接屏（isVirtualDeviceFlag: true, 真实第三方 vendorId/modelId）
    let dlFlags = DisplayPowerPolicy.classifyDisplayFlags(
        isBuiltin: false,
        isVirtualDeviceFlag: true,
        isAirPlayFlag: false,
        isDfrFlag: false,
        hasIODisplayLocation: true,
        vendorId: 0x61a9,
        modelId: 0x27b2
    )
    try expectEqual(dlFlags.isVirtual, false)
    let displayLink = SystemDisplayInfo(
        id: 20,
        name: "DisplayLink Monitor",
        isBuiltin: false,
        isActive: true,
        isOnline: true,
        isMain: true,
        width: 2560,
        height: 1440,
        isVirtual: dlFlags.isVirtual,
        isAirPlay: dlFlags.isAirPlay,
        vendorId: 0x61a9,
        modelId: 0x27b2
    )
    try expectEqual(displayLink.isPhysicalExternal, true)

    let builtinOn = SystemDisplayInfo(id: 1, name: "内置显示器", isBuiltin: true, isActive: true, isOnline: true, isMain: false, width: 3024, height: 1964)
    let builtinOff = SystemDisplayInfo(id: 1, name: "内置显示器", isBuiltin: true, isActive: false, isOnline: false, isMain: false, width: 0, height: 0)
    try expectEqual(DisplayPowerPolicy.canDisable(displayId: 1, among: [builtinOn, displayLink]), true)
    try expectEqual(DisplayPowerPolicy.shouldAutoRecoverHeadless(displays: [builtinOff, displayLink], isTopologyRebuildBusy: false), false)

    // 2. 有线 Sidecar / Apple 虚拟屏（vendorId == 0x610, isVirtualDeviceFlag == true）-> 仍判定为虚拟屏并触发恢复内屏
    let sidecarFlags = DisplayPowerPolicy.classifyDisplayFlags(
        isBuiltin: false,
        isVirtualDeviceFlag: true,
        isAirPlayFlag: false,
        isDfrFlag: false,
        hasIODisplayLocation: true,
        vendorId: 0x610,
        modelId: 0x1234
    )
    try expectEqual(sidecarFlags.isVirtual, true)
    let wiredSidecar = SystemDisplayInfo(
        id: 21,
        name: "Wired Sidecar",
        isBuiltin: false,
        isActive: true,
        isOnline: true,
        isMain: true,
        width: 2388,
        height: 1668,
        isVirtual: sidecarFlags.isVirtual,
        isAirPlay: sidecarFlags.isAirPlay,
        vendorId: 0x610,
        modelId: 0x1234
    )
    try expectEqual(wiredSidecar.isPhysicalExternal, false)
    try expectEqual(DisplayPowerPolicy.canDisable(displayId: 1, among: [builtinOn, wiredSidecar]), false)
    try expectEqual(DisplayPowerPolicy.shouldAutoRecoverHeadless(displays: [builtinOff, wiredSidecar], isTopologyRebuildBusy: false), true)

    // 3. BetterDisplay 无厂商虚拟屏（vendorId == 0, modelId == 0, isVirtualDeviceFlag == true）-> 仍判定为虚拟屏
    let bdFlags = DisplayPowerPolicy.classifyDisplayFlags(
        isBuiltin: false,
        isVirtualDeviceFlag: true,
        isAirPlayFlag: false,
        isDfrFlag: false,
        hasIODisplayLocation: false,
        vendorId: 0,
        modelId: 0
    )
    try expectEqual(bdFlags.isVirtual, true)
    let betterDisplay = SystemDisplayInfo(
        id: 22,
        name: "BetterDisplay Dummy",
        isBuiltin: false,
        isActive: true,
        isOnline: true,
        isMain: true,
        width: 1920,
        height: 1080,
        isVirtual: bdFlags.isVirtual,
        isAirPlay: bdFlags.isAirPlay,
        vendorId: 0,
        modelId: 0
    )
    try expectEqual(betterDisplay.isPhysicalExternal, false)
    try expectEqual(DisplayPowerPolicy.shouldAutoRecoverHeadless(displays: [builtinOff, betterDisplay], isTopologyRebuildBusy: false), true)
}

runTest("SystemDisplayManager 启动时加载持久化的 knownBuiltinDisplayIds") {
    let suite = "com.midisplay.tests.knownBuiltin.\(UUID().uuidString)"
    let defaults = UserDefaults(suiteName: suite)!
    defer { defaults.removePersistentDomain(forName: suite) }

    defaults.set([0, 1, 7], forKey: SystemDisplayManager.knownBuiltinIdsKey)
    let manager = SystemDisplayManager(defaults: defaults)
    try expectEqual(manager.knownBuiltinDisplayIds, [1, 7])
}

runTest("防全黑自动恢复：无物理外接屏但存在 WindowServer 虚拟占位屏活跃时仍必须恢复内置屏") {
    let builtinOff = SystemDisplayInfo(id: 1, name: "内置显示器", isBuiltin: true, isActive: false, isOnline: false, isMain: false, width: 0, height: 0)
    let virtualPlaceholder = SystemDisplayInfo(id: 99, name: "Headless Placeholder", isBuiltin: false, isActive: true, isOnline: true, isMain: true, width: 1920, height: 1080, isVirtual: true, vendorId: 0x756e6b6e, modelId: 0x76697274)
    let displays = [builtinOff, virtualPlaceholder]

    try expectEqual(DisplayPowerPolicy.shouldAutoRecoverHeadless(displays: displays, isTopologyRebuildBusy: false), true)
    try expectEqual(DisplayPowerPolicy.headlessRecoveryTargets(displays: displays, trackedDisabledIds: [1]), [1])
    try expectEqual(DisplayPowerPolicy.headlessRecoveryTargets(displays: displays, trackedDisabledIds: []), [1])
}

runTest("防全黑自动恢复：无物理外接屏但仅剩 AirPlay/Sidecar 活跃时仍必须恢复内置屏") {
    let builtinOff = SystemDisplayInfo(id: 1, name: "内置显示器", isBuiltin: true, isActive: false, isOnline: false, isMain: false, width: 0, height: 0)
    let airPlayActive = SystemDisplayInfo(id: 88, name: "iPad Pro", isBuiltin: false, isActive: true, isOnline: true, isMain: true, width: 2388, height: 1668, isAirPlay: true)
    let displays = [builtinOff, airPlayActive]

    try expectEqual(DisplayPowerPolicy.shouldAutoRecoverHeadless(displays: displays, isTopologyRebuildBusy: false), true)
    try expectEqual(DisplayPowerPolicy.headlessRecoveryTargets(displays: displays, trackedDisabledIds: [1]), [1])
    try expectEqual(DisplayPowerPolicy.headlessRecoveryTargets(displays: displays, trackedDisabledIds: []), [1])
}

runTest("防全黑自动恢复：存在 1 台活跃物理外接屏 + 虚拟屏/AirPlay 时绝不误开内置屏") {
    let builtinOff = SystemDisplayInfo(id: 1, name: "内置显示器", isBuiltin: true, isActive: false, isOnline: false, isMain: false, width: 0, height: 0)
    let physExtActive = SystemDisplayInfo(id: 2, name: "Mi Monitor", isBuiltin: false, isActive: true, isOnline: true, isMain: true, width: 2560, height: 1440, vendorId: 0x61a9, modelId: 0x27b2)
    let virtualActive = SystemDisplayInfo(id: 3, name: "Virtual Dummy", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 1920, height: 1080, isVirtual: true)
    let airPlayActive = SystemDisplayInfo(id: 4, name: "iPad Sidecar", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 2048, height: 1536, isAirPlay: true)
    let displays = [builtinOff, physExtActive, virtualActive, airPlayActive]

    try expectEqual(DisplayPowerPolicy.shouldAutoRecoverHeadless(displays: displays, isTopologyRebuildBusy: false, isClamshellClosed: false, knownBuiltinIds: [1]), false)
    try expectEqual(DisplayPowerPolicy.headlessRecoveryTargets(displays: displays, trackedDisabledIds: [1], knownBuiltinIds: [1]), [])
}

runTest("防全黑自动恢复：合盖态拦截恢复，开盖后立即允许恢复") {
    let builtinOff = SystemDisplayInfo(id: 1, name: "内置显示器", isBuiltin: true, isActive: false, isOnline: false, isMain: false, width: 0, height: 0)
    let virtualActive = SystemDisplayInfo(id: 99, name: "Placeholder", isBuiltin: false, isActive: true, isOnline: true, isMain: true, width: 1920, height: 1080, isVirtual: true)
    let displays = [builtinOff, virtualActive]

    try expectEqual(DisplayPowerPolicy.shouldAutoRecoverHeadless(displays: displays, isTopologyRebuildBusy: false, isClamshellClosed: true), false)
    try expectEqual(DisplayPowerPolicy.shouldAutoRecoverHeadless(displays: displays, isTopologyRebuildBusy: false, isClamshellClosed: false), true)
}

runTest("防全黑自动恢复：内置屏临时缺席快照时凭 knownBuiltinIds 兜底恢复；无内置屏桌面机型按物理外接屏兜底") {
    let virtualOnly = [
        SystemDisplayInfo(id: 99, name: "Placeholder", isBuiltin: false, isActive: true, isOnline: true, isMain: true, width: 1920, height: 1080, isVirtual: true),
    ]

    // 1. 快照中仅剩虚拟占位屏，但 knownBuiltinIds 记录了内置屏 1 -> 必须触发恢复
    try expectEqual(
        DisplayPowerPolicy.shouldAutoRecoverHeadless(displays: virtualOnly, isTopologyRebuildBusy: false, isClamshellClosed: false, knownBuiltinIds: [1]),
        true
    )
    try expectEqual(
        DisplayPowerPolicy.headlessRecoveryTargets(displays: virtualOnly, trackedDisabledIds: [], knownBuiltinIds: [1]),
        [1]
    )

    // 2. 手动拓扑重建期间即便有 knownBuiltinIds 也绝不误触发
    try expectEqual(
        DisplayPowerPolicy.shouldAutoRecoverHeadless(displays: virtualOnly, isTopologyRebuildBusy: true, isClamshellClosed: false, knownBuiltinIds: [1]),
        false
    )

    // 3. 无内置屏桌面机型仅剩虚拟占位屏且无非活跃物理外接屏 -> 不误触发
    try expectEqual(
        DisplayPowerPolicy.shouldAutoRecoverHeadless(displays: virtualOnly, isTopologyRebuildBusy: false, isClamshellClosed: false, knownBuiltinIds: []),
        false
    )

    // 4. 无内置屏桌面机型存在非活跃物理外接屏 + 虚拟占位屏 -> 兜底恢复物理外接屏
    let desktopDisplays = [
        SystemDisplayInfo(id: 2, name: "Mi Monitor", isBuiltin: false, isActive: false, isOnline: true, isMain: false, width: 0, height: 0, vendorId: 0x61a9, modelId: 0x27b2),
        SystemDisplayInfo(id: 99, name: "Placeholder", isBuiltin: false, isActive: true, isOnline: true, isMain: true, width: 1920, height: 1080, isVirtual: true),
    ]
    try expectEqual(
        DisplayPowerPolicy.shouldAutoRecoverHeadless(displays: desktopDisplays, isTopologyRebuildBusy: false, isClamshellClosed: false, knownBuiltinIds: []),
        true
    )
    try expectEqual(
        DisplayPowerPolicy.headlessRecoveryTargets(displays: desktopDisplays, trackedDisabledIds: [], knownBuiltinIds: []),
        [2]
    )
}

runTest("回归：WindowServer 无头摘除态 CoreGraphics boolean_t 返回 -1 与 DisplayID 复用安全防护") {
    // 1. CoreGraphics 对无效或无头摘除态的 DisplayID 返回 0xFFFFFFFF（arm64 为 Int32(-1)，x86_64 为 UInt32.max）
    try expectEqual(DisplayPowerPolicy.isCGBooleanTrue(Int32(-1)), false)
    try expectEqual(DisplayPowerPolicy.isCGBooleanTrue(UInt32(0xffff_ffff)), false)
    try expectEqual(DisplayPowerPolicy.isCGBooleanTrue(Int32(0)), false)
    try expectEqual(DisplayPowerPolicy.isCGBooleanTrue(UInt32(0)), false)
    try expectEqual(DisplayPowerPolicy.isCGBooleanTrue(Int32(1)), true)
    try expectEqual(DisplayPowerPolicy.isCGBooleanTrue(UInt32(1)), true)

    // 实机挑选一个当前不在线的未分配小 ID（如 97..127）验证 CoreGraphics 返回 -1 时绝不误判为 true
    var onlineCount: UInt32 = 0
    _ = CGGetOnlineDisplayList(0, nil, &onlineCount)
    var onlineIds = [CGDirectDisplayID](repeating: 0, count: Int(max(onlineCount, 1)))
    if onlineCount > 0 {
        _ = CGGetOnlineDisplayList(onlineCount, &onlineIds, &onlineCount)
    }
    let liveSet = Set(onlineIds.prefix(Int(onlineCount)))
    if let unallocatedId = (CGDirectDisplayID(97)...CGDirectDisplayID(127)).first(where: { !liveSet.contains($0) }) {
        try expectEqual(DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsActive(unallocatedId)), false)
        try expectEqual(DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsOnline(unallocatedId)), false)
    }

    // 2. 复现真实故障现场（midisplay.log）：
    // 拔掉唯一外接物理屏 id=2 后，WindowServer 切入虚拟占位屏 id=10(0x756e6b6e/0x76697274)，
    // 并把此前软关闭的内置屏 id=1 从活跃表摘除（CGDisplayIsBuiltin/Active/Online 全返回 -1，vendor/model 返回 0xffffffff）。
    var knownBuiltin: Set<CGDirectDisplayID> = [1]
    let isActive1 = DisplayPowerPolicy.isCGBooleanTrue(-1)
    let isOnline1 = DisplayPowerPolicy.isCGBooleanTrue(-1)
    let isBuiltin1 = DisplayPowerPolicy.resolveBuiltinIdentity(
        id: 1,
        rawCGBuiltin: -1,
        isOnline: isOnline1,
        isActive: isActive1,
        knownBuiltinIds: &knownBuiltin
    )
    let cleanEdid1 = DisplayPowerPolicy.sanitizeVendorAndModel(
        rawCGBuiltin: -1,
        rawCGActive: -1,
        vendorId: 0xffff_ffff,
        modelId: 0xffff_ffff
    )
    try expectEqual(isBuiltin1, true)
    try expectEqual(isActive1, false)
    try expectEqual(isOnline1, false)
    try expectEqual(cleanEdid1.vendorId, 0)
    try expectEqual(cleanEdid1.modelId, 0)

    let detachedBuiltin = SystemDisplayInfo(
        id: 1,
        name: "内置显示器",
        isBuiltin: isBuiltin1,
        isActive: isActive1,
        isOnline: isOnline1,
        isMain: false,
        width: 0,
        height: 0,
        vendorId: cleanEdid1.vendorId,
        modelId: cleanEdid1.modelId
    )
    let headlessPlaceholder = SystemDisplayInfo(
        id: 10,
        name: "Headless Placeholder",
        isBuiltin: false,
        isActive: true,
        isOnline: true,
        isMain: true,
        width: 1920,
        height: 1080,
        isVirtual: true,
        vendorId: 0x756e6b6e,
        modelId: 0x76697274
    )
    try expectEqual(
        DisplayPowerPolicy.shouldAutoRecoverHeadless(
            displays: [detachedBuiltin, headlessPlaceholder],
            isTopologyRebuildBusy: false,
            isClamshellClosed: false,
            knownBuiltinIds: knownBuiltin
        ),
        true
    )
    try expectEqual(
        DisplayPowerPolicy.headlessRecoveryTargets(
            displays: [detachedBuiltin, headlessPlaceholder],
            trackedDisabledIds: [],
            knownBuiltinIds: knownBuiltin
        ),
        [1]
    )

    // 3. 已拔出的非内置外接屏（id=5, rawCGBuiltin = -1）绝不误判为内置屏、绝不污染 knownBuiltinIds
    let isBuiltin5 = DisplayPowerPolicy.resolveBuiltinIdentity(
        id: 5,
        rawCGBuiltin: -1,
        isOnline: false,
        isActive: false,
        knownBuiltinIds: &knownBuiltin
    )
    try expectEqual(isBuiltin5, false)
    try expectEqual(knownBuiltin, [1])

    // 4. DisplayID 复用防护：若外接屏复用了旧内置屏 ID（rawCGBuiltin == 0, isOnline == true），必须按实时外接屏处理并剔除过期缓存
    let reusedByExternal = DisplayPowerPolicy.resolveBuiltinIdentity(
        id: 1,
        rawCGBuiltin: 0,
        isOnline: true,
        isActive: true,
        knownBuiltinIds: &knownBuiltin
    )
    try expectEqual(reusedByExternal, false)
    try expectEqual(knownBuiltin.contains(1), false)
}

runTest("会话级配置回滚门禁与精确清理追踪集合：外接屏活跃时禁调全局回滚，部分点亮时保留未激活屏追踪") {
    // 1. 仅在「未合盖 + 全机无活跃物理屏」时才允许调用 CGRestorePermanentDisplayConfiguration()
    try expectEqual(
        DisplayPowerPolicy.shouldFallbackToRestorePermanentConfig(
            clamshellClosed: false,
            hasLiveActivePhysicalDisplay: false
        ),
        true
    )
    try expectEqual(
        DisplayPowerPolicy.shouldFallbackToRestorePermanentConfig(
            clamshellClosed: false,
            hasLiveActivePhysicalDisplay: true
        ),
        false,
        "外接物理屏仍活跃时不得触发全局会话回滚，避免误重置外接屏临时配置"
    )
    try expectEqual(
        DisplayPowerPolicy.shouldFallbackToRestorePermanentConfig(
            clamshellClosed: true,
            hasLiveActivePhysicalDisplay: false
        ),
        false,
        "合盖状态下不得触发全局会话回滚点亮内屏"
    )

    // 2. 部分屏幕恢复活跃时仅剔除已活跃 ID，保留仍处于关闭/离线态的其余受追踪屏幕（禁止粗暴 removeAll）
    let tracked: Set<CGDirectDisplayID> = [1, 4, 7]
    let activeNow: Set<CGDirectDisplayID> = [1]
    let remaining = DisplayPowerPolicy.prunedTrackedDisabledIds(tracked) { id in
        activeNow.contains(id)
    }
    try expectEqual(remaining, [4, 7])

    let allActive: Set<CGDirectDisplayID> = [1, 4, 7]
    let emptyRemaining = DisplayPowerPolicy.prunedTrackedDisabledIds(tracked) { id in
        allActive.contains(id)
    }
    try expectEqual(emptyRemaining, [])
}

runTest("防全黑关闭护栏 canDisable：仅剩 1 台活跃物理屏 + 虚拟屏/AirPlay 时禁止关闭物理屏，双物理屏时允许关闭") {
    let builtinActive = SystemDisplayInfo(id: 1, name: "内置显示器", isBuiltin: true, isActive: true, isOnline: true, isMain: true, width: 3024, height: 1964)
    let virtualActive = SystemDisplayInfo(id: 2, name: "Virtual Dummy", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 1920, height: 1080, isVirtual: true)
    let airPlayActive = SystemDisplayInfo(id: 3, name: "iPad Sidecar", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 2048, height: 1536, isAirPlay: true)
    let physExtActive = SystemDisplayInfo(id: 4, name: "Mi Monitor", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 2560, height: 1440, vendorId: 0x61a9, modelId: 0x27b2)

    // 仅剩内置屏 + 虚拟屏：拒绝关闭内置屏，允许关闭虚拟屏
    try expectEqual(DisplayPowerPolicy.canDisable(displayId: 1, among: [builtinActive, virtualActive]), false)
    try expectEqual(DisplayPowerPolicy.canDisable(displayId: 2, among: [builtinActive, virtualActive]), true)

    // 仅剩内置屏 + AirPlay：拒绝关闭内置屏，允许关闭 AirPlay
    try expectEqual(DisplayPowerPolicy.canDisable(displayId: 1, among: [builtinActive, airPlayActive]), false)
    try expectEqual(DisplayPowerPolicy.canDisable(displayId: 3, among: [builtinActive, airPlayActive]), true)

    // 仅剩内置屏 + 虚拟屏 + AirPlay：仍拒绝关闭唯一物理屏
    try expectEqual(DisplayPowerPolicy.canDisable(displayId: 1, among: [builtinActive, virtualActive, airPlayActive]), false)

    // 存在 2 台活跃真实物理屏：允许关闭任意一台
    try expectEqual(DisplayPowerPolicy.canDisable(displayId: 1, among: [builtinActive, physExtActive, virtualActive]), true)
    try expectEqual(DisplayPowerPolicy.canDisable(displayId: 4, among: [builtinActive, physExtActive, virtualActive]), true)
}

runTest("恢复诊断摘要与报告结构：格式紧凑可读且准确反映成功状态") {
    let suite = "MonitorSwitchTests.diagnostic.\(UUID().uuidString)"
    guard let defaults = UserDefaults(suiteName: suite) else {
        throw AssertionFailure(description: "无法创建测试用 UserDefaults")
    }
    defer { defaults.removePersistentDomain(forName: suite) }

    let manager = SystemDisplayManager(defaults: defaults)
    let sampleDisplays = [
        SystemDisplayInfo(id: 1, name: "内置显示器", isBuiltin: true, isActive: false, isOnline: false, isMain: false, width: 0, height: 0),
        SystemDisplayInfo(id: 2, name: "Mi Monitor", isBuiltin: false, isActive: true, isOnline: true, isMain: true, width: 2560, height: 1440, vendorId: 0x61a9, modelId: 0x27b2),
        SystemDisplayInfo(id: 3, name: "Dummy", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 1920, height: 1080, isVirtual: true),
        SystemDisplayInfo(id: 4, name: "iPad", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 2048, height: 1536, isAirPlay: true),
    ]
    let summary = manager.diagnosticSnapshotSummary(displays: sampleDisplays)
    try expect(summary.contains("id=1(builtin active=0 online=0)"), "应包含内置屏摘要: \(summary)")
    try expect(summary.contains("id=2(ext-phys active=1 online=1 2560x1440 vendor=0x61a9 model=0x27b2)"), "应包含物理外接屏摘要: \(summary)")
    try expect(summary.contains("id=3(ext-virtual active=1 online=1 1920x1080)"), "应包含虚拟屏摘要: \(summary)")
    try expect(summary.contains("id=4(ext-airplay active=1 online=1 2048x1536)"), "应包含 AirPlay 摘要: \(summary)")

    let failedReport = HeadlessRecoveryReport(targets: [1], attempts: [], activatedDisplayId: nil)
    try expectEqual(failedReport.succeeded, false)
    let okAttempt = DisplayRecoveryAttempt(displayId: 1, isBuiltin: true, scopeLabel: "forSession", configureStatus: 0, commitStatus: 0, isActiveAfterCommit: true)
    let okReport = HeadlessRecoveryReport(targets: [1], attempts: [okAttempt], activatedDisplayId: 1)
    try expectEqual(okReport.succeeded, true)
}

print("BrightnessKeys & DisplayCursorResolver:")
runTest("亮度键独立拦截：开启时成对消费亮度增减，按住 Option 透传，关闭时放行系统") {
    var policy = VolumeKeyPolicy()
    let upDown = VolumeKeyEvent(keyCode: VolumeKeyEvent.keyBrightnessUp, state: .down, isRepeat: false, modifiers: [])
    let upUp = VolumeKeyEvent(keyCode: VolumeKeyEvent.keyBrightnessUp, state: .up, isRepeat: false, modifiers: [])
    let downRepeat = VolumeKeyEvent(keyCode: VolumeKeyEvent.keyBrightnessDown, state: .down, isRepeat: true, modifiers: [])
    let downUp = VolumeKeyEvent(keyCode: VolumeKeyEvent.keyBrightnessDown, state: .up, isRepeat: false, modifiers: [])

    // 仅开启音量键、未开启亮度键时放行给系统
    try expectEqual(policy.decide(event: upDown, shouldCaptureVolume: true, shouldCaptureBrightness: false), .passThrough)

    // 鼠标在红米屏上时消费亮度键（抬起时精确回报 Released 以供状态机取消倒计时/解除屏蔽）
    try expectEqual(policy.decide(event: upDown, shouldCaptureVolume: false, shouldCaptureBrightness: true), .consume(.brightnessUp(isRepeat: false)))
    try expectEqual(policy.decide(event: upUp, shouldCaptureVolume: false, shouldCaptureBrightness: false), .consume(.brightnessUpReleased))
    try expectEqual(policy.decide(event: downRepeat, shouldCaptureVolume: false, shouldCaptureBrightness: true), .consume(.brightnessDown(isRepeat: true)))
    try expectEqual(policy.decide(event: downUp, shouldCaptureVolume: false, shouldCaptureBrightness: true), .consume(.brightnessDownReleased))

    // 按住 Option 剥离标志透传系统亮度
    let optDown = VolumeKeyEvent(keyCode: VolumeKeyEvent.keyBrightnessUp, state: .down, isRepeat: false, modifiers: [.option])
    try expectEqual(policy.decide(event: optDown, shouldCaptureVolume: false, shouldCaptureBrightness: true), .passThroughStrippingOption)
    try expectEqual(policy.decide(event: upUp, shouldCaptureVolume: false, shouldCaptureBrightness: true), .passThroughStrippingOption)
}

runTest("鼠标所在屏幕路由：内置屏放行、显式绑定优先、未绑定按外接屏顺序兜底") {
    let builtin = SystemDisplayInfo(id: 1, name: "内置显示器", isBuiltin: true, isActive: true, isOnline: true, isMain: false, width: 3024, height: 1964)
    let extMain = SystemDisplayInfo(id: 2, name: "Mi Monitor (2)", isBuiltin: false, isActive: true, isOnline: true, isMain: true, width: 2560, height: 1440, vendorId: 0x61A9, modelId: 0x27B3)
    let extSide = SystemDisplayInfo(id: 3, name: "Mi Monitor (1)", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 1440, height: 2560, vendorId: 0x61A9, modelId: 0x27B3)
    let displays = [builtin, extMain, extSide]

    let mA = UUID()
    let mB = UUID()

    // 1. 显式绑定精确路由
    let bound = [
        DisplayCursorResolver.MonitorBinding(monitorId: mA, linkedDisplayId: 3, isOnline: true),
        DisplayCursorResolver.MonitorBinding(monitorId: mB, linkedDisplayId: 2, isOnline: true),
    ]
    try expectEqual(DisplayCursorResolver.resolveMonitor(atDisplayId: 1, displays: displays, monitors: bound), nil)
    try expectEqual(DisplayCursorResolver.resolveMonitor(atDisplayId: 2, displays: displays, monitors: bound), mB)
    try expectEqual(DisplayCursorResolver.resolveMonitor(atDisplayId: 3, displays: displays, monitors: bound), mA)

    // 2. 目标离线时返回 nil（放行系统）
    let offlineBound = [
        DisplayCursorResolver.MonitorBinding(monitorId: mA, linkedDisplayId: 3, isOnline: false),
    ]
    try expectEqual(DisplayCursorResolver.resolveMonitor(atDisplayId: 3, displays: displays, monitors: offlineBound), nil)

    // 3. 未绑定时自动按外接屏（主屏优先）一一兜底对应
    let unbound = [
        DisplayCursorResolver.MonitorBinding(monitorId: mA, linkedDisplayId: nil, isOnline: true),
        DisplayCursorResolver.MonitorBinding(monitorId: mB, linkedDisplayId: nil, isOnline: true),
    ]
    try expectEqual(DisplayCursorResolver.resolveMonitor(atDisplayId: 2, displays: displays, monitors: unbound), mA)
    try expectEqual(DisplayCursorResolver.resolveMonitor(atDisplayId: 3, displays: displays, monitors: unbound), mB)
}

runTest("VolumeKeyTarget 编解码往返：支持跟随鼠标（默认）、跟随面板选中与固定显示器") {
    let fixedId = UUID()
    for target in [VolumeKeyTarget.cursor, .selected, .monitor(fixedId)] {
        let data = try JSONEncoder().encode(target)
        let decoded = try JSONDecoder().decode(VolumeKeyTarget.self, from: data)
        try expectEqual(decoded, target)
    }
}

print("BLE discovery:")
runTest("同一外设的广播包与扫描响应合并为一条，已识别的设备 ID 不被无 ID 回调覆盖") {
    let uuid = UUID()
    let withId = DiscoveredBleMonitor(peripheralUUID: uuid, deviceId: "6834A8E9", name: "A", rssi: -59, lastSeen: Date())
    let withoutId = DiscoveredBleMonitor(peripheralUUID: uuid, deviceId: nil, name: "B", rssi: -67, lastSeen: Date())

    let kept = withoutId.merged(over: withId)
    try expectEqual(kept.deviceId, "6834A8E9", "应沿用已识别的 ID")
    try expectEqual(kept.rssi, -67, "信号强度取最新值")
    try expectEqual(kept.name, "B")

    try expectEqual(withId.merged(over: withoutId).deviceId, "6834A8E9", "扫描响应到达后补上 ID")
    try expect(withoutId.merged(over: nil).deviceId == nil, "真正的旧版 APK 仍无 ID")
    let other = DiscoveredBleMonitor(peripheralUUID: UUID(), deviceId: "CB4E64FF", name: "C", rssi: -54, lastSeen: Date())
    try expect(withoutId.merged(over: other).deviceId == nil, "不同外设不得串用 ID")
}

print("BleProvisioner:")
runTest("随机 Token 为 8 位数字；已有的非默认 Token 沿用，默认或非法 Token 换新") {
    for _ in 0..<50 {
        let token = BleProvisioner.randomToken()
        try expectEqual(token.count, 8)
        try expect(token.allSatisfy { ("0"..."9").contains($0) }, "应全为数字: \(token)")
    }
    try expectEqual(BleProvisioner.tokenToProvision(existing: "71833459"), "71833459")
    try expect(BleProvisioner.tokenToProvision(existing: Config.defaultBleToken) != Config.defaultBleToken, "旧默认值必须换新")
    try expectEqual(BleProvisioner.tokenToProvision(existing: nil).count, 8)
    try expectEqual(BleProvisioner.tokenToProvision(existing: "").count, 8)
    try expect(BleProvisioner.tokenToProvision(existing: "bad\ntoken") != "bad\ntoken", "含控制字符的 Token 不得沿用")
    try expectEqual(BleProvisioner.hexEncode("59035748"), "3539303335373438")
}
runTest("解析 am broadcast 结果：读出受理状态与设备 ID") {
    let ok = BleProvisioner.parseBroadcast("Broadcasting: Intent { ... }\nBroadcast completed: result=-1, data=\"CB4E64FF\"")
    try expect(ok.accepted, "result=-1 表示受理")
    try expectEqual(ok.deviceId, "CB4E64FF")
    let legacy = BleProvisioner.parseBroadcast("Broadcast completed: result=-1")
    try expect(legacy.accepted && legacy.deviceId == nil, "旧版 APK 不回传设备 ID")
    let rejected = BleProvisioner.parseBroadcast("Broadcast completed: result=0")
    try expect(!rejected.accepted, "result=0 表示被拒绝")
    try expect(BleProvisioner.parseBroadcast("Broadcast completed: result=-1, data=\"zz\"").deviceId == nil, "非法 ID 被丢弃")
}
runTest("无障碍服务列表合并：不重复添加，保留已有项，遇到可疑字符放弃改动") {
    let svc = "com.monitorswitch.ble/.KeepAliveAccessibilityService"
    try expectEqual(BleProvisioner.mergedAccessibilityServices("null"), svc)
    try expectEqual(BleProvisioner.mergedAccessibilityServices(""), svc)
    try expectEqual(BleProvisioner.mergedAccessibilityServices("a.b/.C\n"), "a.b/.C:" + svc)
    try expect(BleProvisioner.mergedAccessibilityServices("a.b/.C:" + svc) == nil, "已启用则不改")
    try expect(BleProvisioner.mergedAccessibilityServices("com.monitorswitch.ble/com.monitorswitch.ble.KeepAliveAccessibilityService") == nil, "全名形式也算已启用")
    try expect(BleProvisioner.mergedAccessibilityServices("a.b/.C'; reboot") == nil, "可疑字符不拼进 shell")
}
runTest("一键配置链接：双兼容 midisplay://provision 与旧版 monitorswitch://provision 及 IPv4 校验") {
    let newScheme = BleProvisioner.parseProvisionURL(URL(string: "midisplay://provision?adb=192.168.3.160&name=%E4%B9%A6%E6%88%BF")!)
    try expectEqual(newScheme?.address, "192.168.3.160:5555")
    try expectEqual(newScheme?.name, "书房")
    try expectEqual(BleProvisioner.parseProvisionURL(URL(string: "MIDISPLAY://provision?adb=10.0.0.9:5556")!)?.address, "10.0.0.9:5556")

    let legacyScheme = BleProvisioner.parseProvisionURL(URL(string: "monitorswitch://provision?adb=192.168.3.160&name=%E4%B9%A6%E6%88%BF")!)
    try expectEqual(legacyScheme?.address, "192.168.3.160:5555")
    try expectEqual(legacyScheme?.name, "书房")
    try expectEqual(BleProvisioner.parseProvisionURL(URL(string: "monitorswitch://provision?adb=10.0.0.8:5556")!)?.address, "10.0.0.8:5556")
    try expect(BleProvisioner.parseProvisionURL(URL(string: "midisplay://provision?adb=10.0.0.8")!)?.name == nil, "未提供名称")
    for bad in [
        "midisplay://provision", "midisplay://provision?adb=evil.example.com",
        "midisplay://other?adb=1.2.3.4",
        "monitorswitch://provision", "monitorswitch://provision?adb=evil.example.com",
        "monitorswitch://provision?adb=192.168.3.160%3B%20reboot", "monitorswitch://provision?adb=999.1.1.1",
        "monitorswitch://provision?adb=1.2.3.4:99999", "monitorswitch://other?adb=1.2.3.4", "https://provision?adb=1.2.3.4",
    ] {
        try expect(BleProvisioner.parseProvisionURL(URL(string: bad)!) == nil, "应拒绝: \(bad)")
    }
}
runTest("安装失败归因：签名不一致单独提示，其余取最后一行") {
    try expectEqual(
        BleProvisioner.classifyInstallFailure("adb: failed to install x.apk: Failure [INSTALL_FAILED_UPDATE_INCOMPATIBLE: signatures do not match]"),
        .signatureMismatch
    )
    try expectEqual(BleProvisioner.classifyInstallFailure("Performing Streamed Install\nFailure [INSTALL_FAILED_INSUFFICIENT_STORAGE]\n"),
                    .installFailed("Failure [INSTALL_FAILED_INSUFFICIENT_STORAGE]"))
}

print("DisplayPower persistence:")
runTest("软关闭屏幕记录落盘：重启后可读回，恢复后清空，损坏数据被忽略") {
    let suite = "MonitorSwitchTests.displayPower.\(UUID().uuidString)"
    guard let defaults = UserDefaults(suiteName: suite) else {
        throw AssertionFailure(description: "无法创建测试用 UserDefaults")
    }
    defer { defaults.removePersistentDomain(forName: suite) }
    let key = SystemDisplayManager.trackedDisabledKey

    try expect(!SystemDisplayManager(defaults: defaults).hasTrackedDisabledDisplays, "初始应无记录")

    // 模拟上次崩溃遗留的记录（ID 在本机不存在，恢复时不会真正改动任何屏幕）；0 与越界值应被丢弃
    defaults.set([0, -1, 4_000_000_001, Int(UInt32.max) + 1], forKey: key)
    let recovered = SystemDisplayManager(defaults: defaults)
    try expect(recovered.hasTrackedDisabledDisplays, "应读回上次遗留的记录")
    recovered.restoreTrackedDisabled()
    try expect(!recovered.hasTrackedDisabledDisplays, "恢复后应清空记录")
    try expect(defaults.object(forKey: key) == nil, "恢复后应移除落盘记录")

    defaults.set("garbage", forKey: key)
    try expect(!SystemDisplayManager(defaults: defaults).hasTrackedDisabledDisplays, "损坏数据应被忽略")
}

runPictureDimmingTests()
runLanScannerTests()
runInputHotkeyTests()
runSystemUXTests()
runPermissionManagerTests()
runDisplayIdentityRotationTests()
runSilentVolumeOsdTests()
runBrightnessScreenOffTests()
runScreenSettingsTests()
runTopologyRebuildTests()
runDisplayHandoffTests()
runMenuBarPanelTests()
runAppUpdaterTests()
runAppLoggerTests()
runSmartTopologyTests()
runWave1CoreProtocolTests()
runWave1MediaKeysTests()
runOffHostDisconnectTests()
runDdcTests()
runPeerTests()
runPhysicalTopologyTests()
runClipboardAndFileSyncTests()
runSoftKvmTests()

print("")
if failedTests == 0 {
    print("✅ 全部 \(totalTests) 项 macOS 核心测试通过")
    exit(0)
} else {
    fputs("❌ \(failedTests)/\(totalTests) 项测试失败\n", stderr)
    exit(1)
}
