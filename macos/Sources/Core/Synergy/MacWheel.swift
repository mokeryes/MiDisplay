import CoreGraphics
import Foundation

/// 只属于这台 Mac，不随跨屏速度或布局同步到另一台电脑。
struct MacWheelOptions: Equatable {
    private static let reverseKey = "MiDisplay.mouse.reverseWheel"
    private static let trackpadReverseKey = "MiDisplay.mouse.reverseTrackpad"
    private static let smoothKey = "MiDisplay.mouse.smoothWheel"
    var reverse: Bool
    var trackpadReverse: Bool
    var smooth: Bool
    var active: Bool { reverse || trackpadReverse || smooth }

    // 不接管缩放等快捷键，Shift + 滚轮可由应用转换成横向滚动。
    private func canAdjust(_ flags: CGEventFlags) -> Bool {
        flags.intersection([.maskControl, .maskCommand, .maskAlternate, .maskShift]).isEmpty
    }

    func shouldSmooth(continuous: Bool, flags: CGEventFlags) -> Bool {
        smooth && !continuous && canAdjust(flags)
    }

    func shouldReverse(continuous: Bool, flags: CGEventFlags) -> Bool {
        (continuous ? trackpadReverse : reverse) && canAdjust(flags)
    }

    init(defaults: UserDefaults = .standard) {
        reverse = defaults.bool(forKey: Self.reverseKey)
        trackpadReverse = defaults.bool(forKey: Self.trackpadReverseKey)
        smooth = defaults.bool(forKey: Self.smoothKey)
    }

    func save(to defaults: UserDefaults = .standard) {
        defaults.set(reverse, forKey: Self.reverseKey)
        defaults.set(trackpadReverse, forKey: Self.trackpadReverseKey)
        defaults.set(smooth, forKey: Self.smoothKey)
    }

    /// 仅离散滚轮平滑时需要新帧。其他情况原地调整当前事件或直接放行。
    func prepareLocalScroll(_ event: CGEvent) -> KvmWheelFrame? {
        guard active, event.type == .scrollWheel,
              event.getIntegerValueField(.eventSourceUnixProcessID) == 0,
              event.getIntegerValueField(.eventSourceUserData) != SoftKvmWireConstants.selfInjectedMagicTag
        else { return nil }
        // Quartz 的连续滚动标记和手势相位用于识别触控板，包括手指离开后的惯性。
        let continuous = event.getIntegerValueField(.scrollWheelEventIsContinuous) != 0
            || event.getIntegerValueField(.scrollWheelEventScrollPhase) != 0
            || event.getIntegerValueField(.scrollWheelEventMomentumPhase) != 0
        if shouldSmooth(continuous: continuous, flags: event.flags),
           let frame = KvmWheelFrame(discrete: event) {
            // 平滑帧在 MacWheelPlayback 中统一决定方向，避免两次反转。
            return frame
        }
        if shouldReverse(continuous: continuous, flags: event.flags) {
            Self.reverseVerticalScroll(event, continuous: continuous)
        }
        return nil
    }

    /// 只改纵向，保留横向导航、手势相位、惯性和原生滚动精度。
    static func reverseVerticalScroll(_ event: CGEvent, continuous: Bool) {
        let lines = event.getIntegerValueField(.scrollWheelEventDeltaAxis1)
        let fixed = event.getDoubleValueField(.scrollWheelEventFixedPtDeltaAxis1)
        let points = event.getIntegerValueField(.scrollWheelEventPointDeltaAxis1)
        guard lines != 0 || fixed != 0 || points != 0 else { return }
        event.setIntegerValueField(.scrollWheelEventDeltaAxis1, value: 0 &- lines)
        event.setDoubleValueField(.scrollWheelEventFixedPtDeltaAxis1, value: -fixed)
        event.setIntegerValueField(.scrollWheelEventPointDeltaAxis1, value: 0 &- points)
        // 已处理的离散滚轮不要再被 Mos 反转。触控板的原始计数不变。
        if !continuous { event.setIntegerValueField(.scrollWheelEventScrollCount, value: 1) }
    }
}

/// 本地离散滚轮平滑和远端滚轮统一以 Quartz 像素表示。
struct KvmWheelFrame {
    var deltaX: Int32
    var deltaY: Int32
    let location: CGPoint
    let flags: CGEventFlags
    let remote: Bool
    let continuous: Bool

    fileprivate init?(discrete event: CGEvent) {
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
        var next = frame
        if options.shouldReverse(continuous: frame.continuous, flags: frame.flags) {
            next.deltaY = Int32(clamping: -Int64(frame.deltaY))
        }
        // 跨屏触控板已经是连续输入，不进行二次平滑。
        guard options.shouldSmooth(continuous: frame.continuous, flags: frame.flags) else {
            reset()
            return next
        }
        if let old = target, old.remote != frame.remote || old.flags != frame.flags
            || abs(old.location.x - frame.location.x) > 12 || abs(old.location.y - frame.location.y) > 12 {
            reset()
        }
        target = next
        let delta = smoother.push(dx: next.deltaX, dy: next.deltaY, nowUs: nowUs)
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
