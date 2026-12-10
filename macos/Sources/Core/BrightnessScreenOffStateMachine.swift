import Foundation

/// 键盘亮度键长按熄屏与一键唤醒的纯逻辑状态机（无 Timer / 硬件依赖，可 100% 确定性单测）：
/// - 正常状态（亮度 > 1）长按亮度减：最低封顶停在 1，松手前绝不触发熄屏倒计时或进入 0；
/// - 已在亮度 1 且松手后，再次收到全新按下（`isRepeat == false`）的亮度减：启动 3.0 秒按住倒计时；
/// - 倒计时期间的 `isRepeat == true` 仅维持按住状态，不重置计时器；
/// - 未满 3.0 秒提前松手（或按下亮度加）：立即取消倒计时，亮度保持 1（按下亮度加则按常规递增）；
/// - 持续按住满 3.0 秒：触发真零亮度熄屏（0），并在松手前屏蔽残余 repeat，防止误唤醒；
/// - 熄屏态（亮度 == 0）下单击任一亮度键（`brightnessUp` 或 `brightnessDown`，`isRepeat == false`）：
///   一律恢复亮度为 10，并屏蔽本次按压松手前的残余 repeat。
struct BrightnessScreenOffStateMachine: Equatable {
    static let defaultHoldDuration: TimeInterval = 3.0
    static let wakeBacklightLevel: Int = 10

    enum Event: Equatable {
        case downPressed(isRepeat: Bool)
        case downReleased
        case upPressed(isRepeat: Bool)
        case upReleased
        case holdTimerCompleted
        case externalBacklightChanged(Int)
    }

    enum Action: Equatable {
        case none
        case setBacklight(Int, showHUD: Bool)
        case startHoldCountdown(duration: TimeInterval)
        case cancelHoldCountdown(restoreHUDAtOne: Bool)
        case enterScreenOff
    }

    private enum DownSession: Equatable {
        case idle
        /// 本次按压开始时亮度 > 1，松手前最低封顶停在 1，绝不进入倒计时
        case dimmingClampedAtOne
        /// 本次按压在亮度 == 1 时开始，正在 3 秒按住熄屏倒计时中
        case holdingForScreenOff
        /// 本次按压已触发熄屏（0）或已从熄屏唤醒（10），松手前忽略全部残余 repeat
        case ignoreUntilRelease
    }

    private enum UpSession: Equatable {
        case idle
        /// 本次按压已从熄屏唤醒至 10，松手前忽略全部残余 repeat
        case ignoreUntilRelease
    }

    let holdDuration: TimeInterval
    private var downSession: DownSession = .idle
    private var upSession: UpSession = .idle

    init(holdDuration: TimeInterval = Self.defaultHoldDuration) {
        self.holdDuration = holdDuration
    }

    var isHoldingForScreenOff: Bool {
        downSession == .holdingForScreenOff
    }

    mutating func reset() {
        downSession = .idle
        upSession = .idle
    }

    /// 处理单次事件，返回控制器应执行的指令。
    /// - Parameters:
    ///   - event: 输入事件
    ///   - currentBacklight: 当前已知亮度（0...100）
    ///   - nextStep: 常规步进计算闭包 `(direction, isRepeat) -> 正步长或 nil（节流跳过）`
    mutating func handle(
        _ event: Event,
        currentBacklight: Int,
        nextStep: (_ direction: Int, _ isRepeat: Bool) -> Int? = { _, _ in 5 }
    ) -> Action {
        let clampedCurrent = min(max(currentBacklight, 0), 100)

        switch event {
        case .downPressed(let isRepeat):
            return handleDownPressed(isRepeat: isRepeat, currentBacklight: clampedCurrent, nextStep: nextStep)

        case .downReleased:
            let wasHolding = (downSession == .holdingForScreenOff)
            downSession = .idle
            return wasHolding ? .cancelHoldCountdown(restoreHUDAtOne: true) : .none

        case .upPressed(let isRepeat):
            return handleUpPressed(isRepeat: isRepeat, currentBacklight: clampedCurrent, nextStep: nextStep)

        case .upReleased:
            upSession = .idle
            return .none

        case .holdTimerCompleted:
            guard downSession == .holdingForScreenOff, clampedCurrent == 1 else {
                return .none
            }
            downSession = .ignoreUntilRelease
            return .enterScreenOff

        case .externalBacklightChanged:
            if downSession == .holdingForScreenOff {
                downSession = .ignoreUntilRelease
                return .cancelHoldCountdown(restoreHUDAtOne: false)
            }
            return .none
        }
    }

    private mutating func handleDownPressed(
        isRepeat: Bool,
        currentBacklight: Int,
        nextStep: (_ direction: Int, _ isRepeat: Bool) -> Int?
    ) -> Action {
        if !isRepeat {
            if currentBacklight == 0 {
                downSession = .ignoreUntilRelease
                return .setBacklight(Self.wakeBacklightLevel, showHUD: true)
            }
            if currentBacklight == 1 {
                downSession = .holdingForScreenOff
                return .startHoldCountdown(duration: holdDuration)
            }
            downSession = .dimmingClampedAtOne
            guard let step = nextStep(-1, false), step > 0 else {
                return .none
            }
            let target = max(1, currentBacklight - step)
            return .setBacklight(target, showHUD: true)
        }

        switch downSession {
        case .ignoreUntilRelease:
            return .none
        case .holdingForScreenOff:
            return .none
        case .dimmingClampedAtOne:
            guard currentBacklight >= 1 else { return .none }
            guard let step = nextStep(-1, true), step > 0 else {
                return .none
            }
            let target = max(1, currentBacklight - step)
            return .setBacklight(target, showHUD: true)
        case .idle:
            // 若在按住中途切换屏幕导致未先收到 isRepeat == false：绝不误触发倒计时或从 0 唤醒
            guard currentBacklight > 1 else { return .none }
            downSession = .dimmingClampedAtOne
            guard let step = nextStep(-1, true), step > 0 else {
                return .none
            }
            let target = max(1, currentBacklight - step)
            return .setBacklight(target, showHUD: true)
        }
    }

    private mutating func handleUpPressed(
        isRepeat: Bool,
        currentBacklight: Int,
        nextStep: (_ direction: Int, _ isRepeat: Bool) -> Int?
    ) -> Action {
        let cancelledHold = (downSession == .holdingForScreenOff)
        if cancelledHold {
            downSession = .ignoreUntilRelease
        }

        if !isRepeat {
            if currentBacklight == 0 {
                upSession = .ignoreUntilRelease
                return .setBacklight(Self.wakeBacklightLevel, showHUD: true)
            }
            upSession = .idle
            guard let step = nextStep(1, false), step > 0 else {
                return cancelledHold ? .cancelHoldCountdown(restoreHUDAtOne: true) : .none
            }
            let target = min(100, max(1, currentBacklight + step))
            return .setBacklight(target, showHUD: true)
        }

        switch upSession {
        case .ignoreUntilRelease:
            return cancelledHold ? .cancelHoldCountdown(restoreHUDAtOne: true) : .none
        case .idle:
            guard currentBacklight >= 1 else { return .none }
            guard let step = nextStep(1, true), step > 0 else {
                return cancelledHold ? .cancelHoldCountdown(restoreHUDAtOne: true) : .none
            }
            let target = min(100, max(1, currentBacklight + step))
            return .setBacklight(target, showHUD: true)
        }
    }
}
