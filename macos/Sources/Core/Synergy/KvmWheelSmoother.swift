/// 平滑已换算成像素的离散滚轮。调用方以约 120 Hz 驱动 tick，实际进度由单调时钟决定。
struct KvmWheelSmoother: Sendable {
    private var x = Axis()
    private var y = Axis()

    var hasPending: Bool { x.remaining != 0 || y.remaining != 0 }

    mutating func push(dx: Int32, dy: Int32, nowUs: Int64) -> (dx: Int32, dy: Int32)? {
        let horizontal = x.advance(dx, nowUs: nowUs)
        let vertical = y.advance(dy, nowUs: nowUs)
        guard horizontal != 0 || vertical != 0 else { return nil }
        return (horizontal, vertical)
    }

    mutating func tick(nowUs: Int64) -> (dx: Int32, dy: Int32)? {
        push(dx: 0, dy: 0, nowUs: nowUs)
    }

    mutating func reset() {
        self = Self()
    }

    private struct Axis: Sendable {
        var remaining: Int64 = 0
        private var initial: Int64 = 0
        private var startUs: Int64 = 0

        mutating func advance(_ delta: Int32, nowUs: Int64) -> Int32 {
            // 反向时只取消当前轴的惯性，避免先多滑一帧或误停另一轴。
            if delta != 0 && (delta < 0) != (remaining < 0) {
                remaining = 0
            }

            // 以起始余量计算二次缓出曲线，逐帧只发差值，跳帧也能补齐全部像素。
            var output: Int64 = 0
            if remaining != 0 && nowUs > startUs {
                let elapsed = nowUs.subtractingReportingOverflow(startUs)
                let fraction = elapsed.overflow ? 0 : max(0, 1 - Double(elapsed.partialValue) / 120_000)
                let target = Int64((Double(initial) * fraction * fraction).rounded())
                if abs(target) < abs(remaining) {
                    output = remaining - target
                    remaining = target
                }
            }

            if delta != 0 {
                // 首帧立即响应，连续拨动时合并未发余量，最后一格后最多再滑 120 ms。
                let pixels = Int64(delta)
                let first = (pixels < 0 ? -1 : 1) * max(1, (abs(pixels) + 4) / 8)
                output += first
                if pixels != first {
                    remaining = Int64(Int32(clamping: remaining + pixels - first))
                    initial = remaining
                    startUs = nowUs
                }
            }
            return Int32(clamping: output)
        }
    }
}
