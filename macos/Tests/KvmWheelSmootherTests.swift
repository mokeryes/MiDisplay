func runKvmWheelSmootherTests() {
    var wheel = KvmWheelSmoother()
    precondition(!wheel.hasPending && wheel.tick(nowUs: 0) == nil)

    // 一格立即起步，按 120 Hz 滚动时前半程较快，结束时恰好输出 30 px。
    let first = wheel.push(dx: 0, dy: 30, nowUs: 0)!
    precondition(first.dx == 0 && first.dy > 0 && first.dy < 10)
    precondition(wheel.hasPending && wheel.tick(nowUs: 0) == nil)
    var total = first.dy
    for frame in 1...15 {
        if let step = wheel.tick(nowUs: Int64(frame) * 8_333) {
            precondition(step.dx == 0 && step.dy > 0)
            total += step.dy
        }
        if frame == 7 { precondition(total > 15 && total < 30) }
        if frame == 11 { precondition(wheel.hasPending) }
    }
    precondition(total == 30 && !wheel.hasPending)

    // 连续拨动时无需等待前一格滑完，计时器延迟也不能漏掉余量。
    var sum: Int32 = 0
    for index in 0..<100 {
        let step = wheel.push(dx: 0, dy: -30, nowUs: Int64(index) * 5_000)!
        precondition(step.dy < 0)
        sum += step.dy
    }
    precondition(sum < -2_500 && sum > -3_000)
    sum += wheel.tick(nowUs: 495_000 + 120_000)!.dy
    precondition(sum == -3_000 && !wheel.hasPending)

    // Y 反向从新一格开始，X 仍然会滚完之前的距离。
    let diagonal = wheel.push(dx: -30, dy: 90, nowUs: 0)!
    let reverse = wheel.push(dx: 0, dy: -30, nowUs: 20_000)!
    precondition(reverse.dy < 0)
    let tail = wheel.tick(nowUs: 150_000)!
    precondition(diagonal.dx + reverse.dx + tail.dx == -30)
    precondition(reverse.dy + tail.dy == -30 && !wheel.hasPending)

    // 单像素直接投递，重复时间戳、时钟回退和跨会话重置都不能产生多余滚动。
    precondition(wheel.push(dx: 1, dy: -1, nowUs: 10)?.dy == -1 && !wheel.hasPending)
    _ = wheel.push(dx: 30, dy: 0, nowUs: 100)
    precondition(wheel.tick(nowUs: 10_000) != nil)
    precondition(wheel.tick(nowUs: 10_000) == nil)
    precondition(wheel.tick(nowUs: 1_000) == nil)
    wheel.reset()
    precondition(!wheel.hasPending && wheel.tick(nowUs: 200_000) == nil)

    let large = wheel.push(dx: .min, dy: .max, nowUs: .min)!
    let rest = wheel.tick(nowUs: .max)!
    precondition(large.dx + rest.dx == Int32.min && large.dy + rest.dy == Int32.max)
    precondition(!wheel.hasPending)
}
