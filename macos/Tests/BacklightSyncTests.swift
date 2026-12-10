import Foundation

private struct BacklightSyncAssertionFailure: Error, CustomStringConvertible {
    let description: String
}

private func blExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw BacklightSyncAssertionFailure(description: message)
    }
}

private func blExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw BacklightSyncAssertionFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

func runBacklightSyncTests() {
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

    print("BacklightSyncQueue:")

    check("空闲态首帧 0ms 立即派发（Leading Edge，无任何防抖等待）") {
        var dispatched: [Int] = []
        var onDispatchTargets: [Int] = []
        var settledValues: [Int?] = []
        var pendingCompletion: ((Int?) -> Void)?

        let queue = BacklightSyncQueue { target, completion in
            dispatched.append(target)
            pendingCompletion = completion
        }
        queue.onDispatch = { onDispatchTargets.append($0) }
        queue.onSettled = { settledValues.append($0) }

        try blExpect(!queue.isInFlight, "初始应为空闲态")
        let startedAt = ProcessInfo.processInfo.systemUptime
        queue.enqueue(55)
        let elapsed = ProcessInfo.processInfo.systemUptime - startedAt

        try blExpectEqual(dispatched, [55], "空闲态首个目标应立即同步派发")
        try blExpectEqual(onDispatchTargets, [55], "onDispatch 应同步回调首帧目标")
        try blExpect(elapsed < 0.05, "首帧派发不应存在防抖延迟，实际耗时 \(elapsed)s")
        try blExpect(queue.isInFlight, "writer 未回调前应处于在途态")
        try blExpectEqual(settledValues.count, 0, "未完成前不应触发 onSettled")

        pendingCompletion?(55)
        try blExpect(!queue.isInFlight, "writer 完成后应立即回到空闲态")
        try blExpectEqual(settledValues, [55], "完成后应收到确认值 55")
    }

    check("在途期间连续入队 10 个步进值自动合并，在途帧一完成立刻仅派发最新值") {
        var dispatched: [Int] = []
        var completions: [(Int, (Int?) -> Void)] = []
        var settledValues: [Int?] = []

        let queue = BacklightSyncQueue { target, completion in
            dispatched.append(target)
            completions.append((target, completion))
        }
        queue.onSettled = { settledValues.append($0) }

        // 首帧 0ms 立刻发出
        queue.enqueue(10)
        try blExpectEqual(dispatched, [10])
        try blExpect(queue.isInFlight, "首帧应在途")

        // 在途期间连续快速入队 10 个步进值：15, 20, ..., 60
        for step in stride(from: 15, through: 60, by: 5) {
            queue.enqueue(step)
        }
        try blExpectEqual(dispatched, [10], "在途期间不得并发派发后续帧")
        try blExpect(queue.hasPendingTarget, "应保留最新待发目标")

        // 首帧完成后，立刻 0ms 无缝派发最新合并值 60，中间 9 个过时值全部丢弃
        completions[0].1(10)
        try blExpectEqual(dispatched, [10, 60], "首帧完成后应只派发最新目标 60")
        try blExpect(queue.isInFlight, "60 仍在途中")
        try blExpect(!queue.hasPendingTarget, "待发槽位已被消费")
        try blExpectEqual(settledValues.count, 0, "仍有最新帧在途，暂不触发 onSettled")

        // 停手终值 60 完成，触发 onSettled(60)
        completions[1].1(60)
        try blExpect(!queue.isInFlight, "全部完成后应回到空闲态")
        try blExpectEqual(settledValues, [60], "停手终值应与 onSettled 一致")
    }

    check("在途期间反复拖动又回到原值时不重复下发，直接以确认值收口") {
        var dispatched: [Int] = []
        var completions: [(Int?) -> Void] = []
        var settledValues: [Int?] = []

        let queue = BacklightSyncQueue { target, completion in
            dispatched.append(target)
            completions.append(completion)
        }
        queue.onSettled = { settledValues.append($0) }

        queue.enqueue(40)
        queue.enqueue(50)
        queue.enqueue(65)
        queue.enqueue(40) // 回到与正在写入值相同的 40

        completions[0](40)
        try blExpectEqual(dispatched, [40], "待发值与刚写完值一致时不应重复派发")
        try blExpect(!queue.isInFlight, "应直接回到空闲态")
        try blExpectEqual(settledValues, [40], "应以确认值 40 触发 onSettled")
    }

    check("cancel() 递增世代令牌：安全屏蔽滞后的旧在途回调且不影响新世代写入") {
        var dispatched: [Int] = []
        var completions: [(Int, (Int?) -> Void)] = []
        var settledValues: [Int?] = []

        let queue = BacklightSyncQueue { target, completion in
            dispatched.append(target)
            completions.append((target, completion))
        }
        queue.onSettled = { settledValues.append($0) }

        queue.enqueue(30)
        queue.enqueue(45)
        try blExpectEqual(dispatched, [30])
        try blExpect(queue.isInFlight, "取消前应在途")

        // 模拟设备断开连接
        queue.cancel()
        try blExpect(!queue.isInFlight, "cancel 后应立即空闲")
        try blExpect(!queue.hasPendingTarget, "cancel 后应清空待发目标")

        // 旧世代滞后回调到达：不得触发 pending(45) 派发，也不得触发 onSettled
        completions[0].1(30)
        try blExpectEqual(dispatched, [30], "旧回调不得触发已取消的待发值 45")
        try blExpectEqual(settledValues.count, 0, "旧回调不得触发 onSettled")

        // 重连后开启新世代写入 80
        queue.enqueue(80)
        try blExpectEqual(dispatched, [30, 80], "新世代首帧应 0ms 立即派发")
        try blExpect(queue.isInFlight, "新世代 80 应在途")

        // 即使旧世代再重复回调一次，也不得干扰新世代 80
        completions[0].1(30)
        try blExpect(queue.isInFlight, "旧回调不得结束新世代")

        // 新世代正常完成（同时验证单帧意外重复回调被安全幂等屏蔽）
        completions[1].1(78)
        completions[1].1(78)
        try blExpect(!queue.isInFlight, "新世代完成后应空闲")
        try blExpectEqual(settledValues, [78], "仅触发一次 onSettled 且携带设备确认值 78")
    }

    check("可选 minInterval 节流：首帧仍 0ms 立即派发，后续帧按间隔合并最新目标后下发") {
        let timerQueue = DispatchQueue(label: "test.backlight.mininterval")
        let lock = NSLock()
        var dispatched: [Int] = []
        let settled = DispatchSemaphore(value: 0)
        var settledValue: Int?
        var fakeClock: TimeInterval = 100.0

        let queue = BacklightSyncQueue(
            minInterval: 0.03,
            timerQueue: timerQueue,
            now: {
                lock.lock(); defer { lock.unlock() }
                return fakeClock
            },
            writer: { target, completion in
                lock.lock()
                dispatched.append(target)
                lock.unlock()
                // 同步立即完成写入（模拟 0ms 完成），触发 minInterval 检查
                completion(target)
            }
        )
        queue.onSettled = { value in
            lock.lock()
            settledValue = value
            lock.unlock()
            if value == 90 {
                settled.signal()
            }
        }

        // 首帧 0ms 立即派发并立即完成
        queue.enqueue(20)
        lock.lock()
        let firstBatch = dispatched
        lock.unlock()
        try blExpectEqual(firstBatch, [20], "首帧必须 0ms 立即派发")

        // 5ms 后连续入队多个目标：在 minInterval(30ms) 内应合并为最新值 90
        lock.lock(); fakeClock = 100.005; lock.unlock()
        queue.enqueue(40)
        queue.enqueue(65)
        queue.enqueue(90)
        lock.lock()
        let midBatch = dispatched
        lock.unlock()
        try blExpectEqual(midBatch, [20], "未到 minInterval 前暂不派发第二帧")

        lock.lock(); fakeClock = 100.05; lock.unlock()
        try blExpect(settled.wait(timeout: .now() + 1.0) == .success, "到达 minInterval 后应自动派发并落稳")
        lock.lock()
        let finalBatch = dispatched
        let finalSettled = settledValue
        lock.unlock()
        try blExpectEqual(finalBatch, [20, 90], "间隔到达后只应派发最新合并值 90")
        try blExpectEqual(finalSettled, 90)
    }

    if failed > 0 {
        fputs("❌ BacklightSyncTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    } else {
        print("✅ 全部 \(passed) 项 BacklightSyncQueue 单元测试通过")
    }
}
