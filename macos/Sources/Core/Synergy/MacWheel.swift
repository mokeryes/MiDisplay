import CoreGraphics
import Foundation

/// 只属于这台 Mac，不随跨屏速度或布局同步到另一台电脑。
struct MacWheelOptions: Equatable {
    private static let smoothKey = "MiDisplay.mouse.smoothWheel"
    var smooth: Bool

    func shouldSmooth(flags: CGEventFlags) -> Bool {
        smooth && flags.intersection([.maskControl, .maskCommand, .maskAlternate]).isEmpty
    }

    init(defaults: UserDefaults = .standard) {
        smooth = defaults.bool(forKey: Self.smoothKey)
    }

    func save(to defaults: UserDefaults = .standard) {
        defaults.set(smooth, forKey: Self.smoothKey)
    }
}

/// 本地与远端滚轮统一以 Quartz 像素表示。触控板、惯性和合成事件不重复处理。
struct KvmWheelFrame {
    var deltaX: Int32
    var deltaY: Int32
    let location: CGPoint
    let flags: CGEventFlags
    let remote: Bool
    let continuous: Bool

    init?(physical event: CGEvent) {
        guard event.type == .scrollWheel,
              event.getIntegerValueField(.eventSourceUnixProcessID) == 0,
              event.getIntegerValueField(.eventSourceUserData) != SoftKvmWireConstants.selfInjectedMagicTag,
              event.getIntegerValueField(.scrollWheelEventIsContinuous) == 0,
              event.getIntegerValueField(.scrollWheelEventScrollPhase) == 0,
              event.getIntegerValueField(.scrollWheelEventMomentumPhase) == 0 else { return nil }
        func pixels(_ point: CGEventField, _ line: CGEventField) -> Int32 {
            let value = event.getIntegerValueField(point)
            if value != 0 { return Int32(clamping: value) }
            // 部分离散鼠标只有行数。保持与跨屏滚轮每格 30px 的后备换算一致。
            let lines = Int32(clamping: event.getIntegerValueField(line))
            return Int32(clamping: Int64(lines) * 30)
        }
        self.init(
            localX: pixels(.scrollWheelEventPointDeltaAxis2, .scrollWheelEventDeltaAxis2),
            localY: pixels(.scrollWheelEventPointDeltaAxis1, .scrollWheelEventDeltaAxis1),
            location: event.location, flags: event.flags
        )
    }

    init?(localX: Int32, localY: Int32, location: CGPoint, flags: CGEventFlags) {
        guard localX != 0 || localY != 0 else { return nil }
        deltaX = localX
        deltaY = localY
        self.location = location
        self.flags = flags
        remote = false
        continuous = false
    }

    init?(
        event: KvmInputEvent,
        accumulator: inout KvmScrollWheelAccumulator, location: CGPoint, flags: CGEventFlags
    ) {
        guard event.kind == .mouseWheel,
              let delta = accumulator.decodeIncoming(
                wireX: event.valX, wireY: event.valY, isContinuous: event.isContinuousWheel
              ) else { return nil }
        deltaX = delta.deltaX
        deltaY = delta.deltaY
        self.location = location
        self.flags = flags
        remote = true
        continuous = event.isContinuousWheel
    }

    func makeEvent(source: CGEventSource?) -> CGEvent? {
        guard let cg = CGEvent(
            scrollWheelEvent2Source: source, units: .pixel, wheelCount: 2,
            wheel1: deltaY, wheel2: deltaX, wheel3: 0
        ) else { return nil }
        cg.location = location
        cg.flags = flags
        cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
        // Mos 4.4.1 对未列入远控名单的来源还会检查 scrollCount 或手势相位。
        // 每帧是一次独立的像素滚动，不伪造需要后续 ended 的触控板手势。
        cg.setIntegerValueField(.scrollWheelEventIsContinuous, value: 1)
        cg.setIntegerValueField(.scrollWheelEventScrollCount, value: 1)
        return cg
    }
}

/// 一次滚动只保留一个目标。换设备、修饰键或光标落点时结束上一段。
struct MacWheelPlayback {
    private var smoother = KvmWheelSmoother()
    private var target: KvmWheelFrame?
    var hasPending: Bool { smoother.hasPending }

    mutating func reset() {
        smoother.reset()
        target = nil
    }

    mutating func push(_ frame: KvmWheelFrame, options: MacWheelOptions, nowUs: Int64) -> KvmWheelFrame? {
        // 缩放快捷键保持即时响应，松开修饰键后不留下仍在缩放的尾帧。
        guard !frame.continuous, options.shouldSmooth(flags: frame.flags) else {
            reset()
            return frame
        }
        if let old = target, old.remote != frame.remote || old.flags != frame.flags
            || abs(old.location.x - frame.location.x) > 12 || abs(old.location.y - frame.location.y) > 12 {
            reset()
        }
        target = frame
        let delta = smoother.push(dx: frame.deltaX, dy: frame.deltaY, nowUs: nowUs)
        return output(delta)
    }

    mutating func tick(nowUs: Int64) -> KvmWheelFrame? {
        let delta = smoother.tick(nowUs: nowUs)
        return output(delta)
    }

    private mutating func output(_ delta: (dx: Int32, dy: Int32)?) -> KvmWheelFrame? {
        defer { if !hasPending { target = nil } }
        guard var frame = target, let delta else { return nil }
        frame.deltaX = delta.dx
        frame.deltaY = delta.dy
        return frame
    }
}
