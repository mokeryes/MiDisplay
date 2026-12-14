import AppKit
import ApplicationServices
import IOKit.hid

/// 全局系统音量/亮度键拦截器（基于 CGEventTap + IOHIDManager Consumer 辅助监听，需辅助功能权限）。
/// 事件分类与修饰键策略完全委托给纯状态机 VolumeKeyPolicy，便于单测覆盖。
final class VolumeKeyInterceptor {
    // IOKit hidsystem 稳定常量，避免直接依赖 C 宏导入差异
    private static let nxSysDefinedType: UInt32 = 14
    private static let nxSubtypeAuxControlButtons: Int16 = 8
    private static let keyStateDown: Int32 = 0x0A
    private static let keyStateUp: Int32 = 0x0B
    // 包含设备无关 Option 与左右物理 Option 位，透传系统音量时一并剥离避免误开声音设置
    private static let optionStripMask = CGEventFlags(rawValue: CGEventFlags.maskAlternate.rawValue | 0x00000020 | 0x00000040)

    private var eventTap: CFMachPort?
    private var runLoopSource: CFRunLoopSource?
    private var hidManager: IOHIDManager?
    private var policy = VolumeKeyPolicy()
    private var brightnessDedup = BrightnessKeyDeduplicator()

    var shouldCapture: () -> Bool = { false }
    var shouldCaptureBrightness: () -> Bool = { false }
    var onAction: (VolumeKeyAction) -> Void = { _ in }

    var isRunning: Bool { eventTap != nil }

    static func isAccessibilityTrusted(prompt: Bool = false) -> Bool {
        if prompt {
            let options = [kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String: true] as CFDictionary
            return AXIsProcessTrustedWithOptions(options)
        }
        return AXIsProcessTrusted()
    }

    @discardableResult
    func start() -> Bool {
        if eventTap != nil { return true }
        guard Self.isAccessibilityTrusted(prompt: false) else {
            AppLogger.shared.debug("媒体键事件拦截启动跳过：未授予辅助功能权限", category: .hotkey)
            return false
        }

        let mask = (CGEventMask(1) << Self.nxSysDefinedType)
            | (CGEventMask(1) << CGEventType.keyDown.rawValue)
            | (CGEventMask(1) << CGEventType.keyUp.rawValue)
        let callback: CGEventTapCallBack = { _, type, event, userInfo in
            guard let userInfo else { return Unmanaged.passUnretained(event) }
            let interceptor = Unmanaged<VolumeKeyInterceptor>.fromOpaque(userInfo).takeUnretainedValue()
            return interceptor.handleEvent(type: type, event: event)
        }

        guard let tap = CGEvent.tapCreate(
            tap: .cgSessionEventTap,
            place: .headInsertEventTap,
            options: .defaultTap,
            eventsOfInterest: mask,
            callback: callback,
            userInfo: Unmanaged.passUnretained(self).toOpaque()
        ) else {
            AppLogger.shared.error("媒体键事件拦截启动失败：CGEvent.tapCreate 返回 nil", category: .hotkey)
            return false
        }

        let source = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, tap, 0)
        CFRunLoopAddSource(CFRunLoopGetMain(), source, .commonModes)
        CGEvent.tapEnable(tap: tap, enable: true)
        eventTap = tap
        runLoopSource = source

        startHIDBrightnessListener()

        AppLogger.shared.info("媒体键事件拦截已启动（CGEventTap + IOHID）", category: .hotkey)
        return true
    }

    func stop() {
        let wasRunning = (eventTap != nil || runLoopSource != nil || hidManager != nil)
        stopHIDBrightnessListener()
        if let source = runLoopSource {
            CFRunLoopRemoveSource(CFRunLoopGetMain(), source, .commonModes)
            runLoopSource = nil
        }
        if let tap = eventTap {
            CGEvent.tapEnable(tap: tap, enable: false)
            CFMachPortInvalidate(tap)
            eventTap = nil
        }
        policy.reset()
        brightnessDedup.reset()
        if wasRunning {
            AppLogger.shared.info("媒体键事件拦截已停止", category: .hotkey)
        }
    }

    deinit {
        stop()
    }

    // MARK: - IOHIDManager Consumer 亮度键辅助监听（兜底 Apple Silicon / Magic Keyboard F1/F2）

    private func startHIDBrightnessListener() {
        guard hidManager == nil else { return }

        let manager = IOHIDManagerCreate(kCFAllocatorDefault, IOOptionBits(kIOHIDOptionsTypeNone))
        let matching: CFDictionary = [
            kIOHIDDeviceUsagePageKey as String: Int(BrightnessKeyMapper.hidPageConsumer),
        ] as CFDictionary
        IOHIDManagerSetDeviceMatching(manager, matching)

        let hidCallback: IOHIDValueCallback = { context, _, _, value in
            guard let context else { return }
            let interceptor = Unmanaged<VolumeKeyInterceptor>.fromOpaque(context).takeUnretainedValue()
            interceptor.handleHIDValue(value)
        }
        IOHIDManagerRegisterInputValueCallback(
            manager,
            hidCallback,
            Unmanaged.passUnretained(self).toOpaque()
        )
        IOHIDManagerScheduleWithRunLoop(manager, CFRunLoopGetMain(), CFRunLoopMode.commonModes.rawValue)

        let openResult = IOHIDManagerOpen(manager, IOOptionBits(kIOHIDOptionsTypeNone))
        if openResult != kIOReturnSuccess {
            IOHIDManagerRegisterInputValueCallback(manager, nil, nil)
            IOHIDManagerUnscheduleFromRunLoop(manager, CFRunLoopGetMain(), CFRunLoopMode.commonModes.rawValue)
            AppLogger.shared.debug("IOHIDManager 亮度键辅助监听启动跳过（code=\(openResult)），不影响 CGEventTap", category: .hotkey)
            return
        }

        hidManager = manager
    }

    private func stopHIDBrightnessListener() {
        guard let manager = hidManager else { return }
        hidManager = nil
        IOHIDManagerRegisterInputValueCallback(manager, nil, nil)
        IOHIDManagerUnscheduleFromRunLoop(manager, CFRunLoopGetMain(), CFRunLoopMode.commonModes.rawValue)
        IOHIDManagerClose(manager, IOOptionBits(kIOHIDOptionsTypeNone))
    }

    private func handleHIDValue(_ value: IOHIDValue) {
        let element = IOHIDValueGetElement(value)
        let usagePage = IOHIDElementGetUsagePage(element)
        guard usagePage == BrightnessKeyMapper.hidPageConsumer else { return }

        let usage = IOHIDElementGetUsage(element)
        guard usage == BrightnessKeyMapper.hidUsageBrightnessUp
            || usage == BrightnessKeyMapper.hidUsageBrightnessDown else {
            return
        }

        let integerValue = IOHIDValueGetIntegerValue(value)
        let modifiers = BrightnessKeyMapper.extractModifiers(
            from: CGEventSource.flagsState(.combinedSessionState)
        )
        guard let keyEvent = BrightnessKeyMapper.decodeHIDConsumerBrightness(
            usagePage: usagePage,
            usage: usage,
            integerValue: integerValue,
            modifiers: modifiers
        ) else {
            return
        }

        let now = ProcessInfo.processInfo.systemUptime
        guard brightnessDedup.shouldAcceptHIDEvent(
            keyCode: keyEvent.keyCode,
            state: keyEvent.state,
            at: now
        ) else {
            return
        }

        if case .consume(let action) = policy.decide(
            event: keyEvent,
            shouldCaptureVolume: false,
            shouldCaptureBrightness: shouldCaptureBrightness()
        ), let action {
            onAction(action)
        }
    }

    // MARK: - CGEventTap 处理

    private func handleEvent(type: CGEventType, event: CGEvent) -> Unmanaged<CGEvent>? {
        if type == .tapDisabledByTimeout || type == .tapDisabledByUserInput {
            let reason = (type == .tapDisabledByTimeout) ? "timeout" : "userInput"
            AppLogger.shared.warning("CGEventTap 被系统禁用（reason=\(reason)），自动重新启用", category: .hotkey)
            if let tap = eventTap {
                CGEvent.tapEnable(tap: tap, enable: true)
            }
            return Unmanaged.passUnretained(event)
        }

        // O(1) 快速路径：标准键盘事件仅拦截 F14(107) / F15(113)，其余按键零开销原样放行
        if type == .keyDown || type == .keyUp {
            let rawKeyCode = event.getIntegerValueField(.keyboardEventKeycode)
            guard rawKeyCode == BrightnessKeyMapper.keyCodeF14
                || rawKeyCode == BrightnessKeyMapper.keyCodeF15 else {
                return Unmanaged.passUnretained(event)
            }
            let modifiers = BrightnessKeyMapper.extractModifiers(from: event.flags)
            guard let keyEvent = BrightnessKeyMapper.decodeFunctionBrightnessKey(
                keyCode: rawKeyCode,
                isDown: type == .keyDown,
                isRepeat: event.getIntegerValueField(.keyboardEventAutorepeat) != 0,
                modifiers: modifiers
            ) else {
                return Unmanaged.passUnretained(event)
            }
            return processKeyEvent(keyEvent, cgEvent: event)
        }

        guard type.rawValue == Self.nxSysDefinedType,
              let nsEvent = NSEvent(cgEvent: event),
              nsEvent.type == .systemDefined,
              nsEvent.subtype.rawValue == Self.nxSubtypeAuxControlButtons else {
            return Unmanaged.passUnretained(event)
        }

        let keyEvent = Self.decodeEvent(nsEvent: nsEvent, flags: event.flags)
        return processKeyEvent(keyEvent, cgEvent: event)
    }

    private func processKeyEvent(_ keyEvent: VolumeKeyEvent, cgEvent: CGEvent) -> Unmanaged<CGEvent>? {
        let shouldDispatchAction: Bool
        if keyEvent.isSupportedBrightnessKey {
            shouldDispatchAction = brightnessDedup.recordCGEventAndShouldDispatch(
                keyCode: keyEvent.keyCode,
                state: keyEvent.state,
                isRepeat: keyEvent.isRepeat,
                at: ProcessInfo.processInfo.systemUptime
            )
        } else {
            shouldDispatchAction = true
        }

        switch policy.decide(
            event: keyEvent,
            shouldCaptureVolume: shouldCapture(),
            shouldCaptureBrightness: shouldCaptureBrightness()
        ) {
        case .passThrough:
            if keyEvent.isSupportedBrightnessKey && !shouldDispatchAction && shouldCaptureBrightness() {
                return nil
            }
            return Unmanaged.passUnretained(cgEvent)

        case .passThroughStrippingOption:
            var flags = cgEvent.flags
            flags.subtract(Self.optionStripMask)
            cgEvent.flags = flags
            return Unmanaged.passUnretained(cgEvent)

        case .consume(let action):
            if shouldDispatchAction, let action {
                onAction(action)
            }
            return nil
        }
    }

    private static func decodeEvent(nsEvent: NSEvent, flags: CGEventFlags) -> VolumeKeyEvent {
        let data1 = UInt32(bitPattern: Int32(truncatingIfNeeded: nsEvent.data1))
        let keyCode = Int32((data1 & 0xFFFF0000) >> 16)
        let keyFlags = data1 & 0x0000FFFF
        let rawState = Int32((keyFlags & 0xFF00) >> 8)
        let isRepeat = (keyFlags & 0x1) != 0

        let state: VolumeKeyState
        if rawState == keyStateDown {
            state = .down
        } else if rawState == keyStateUp {
            state = .up
        } else {
            state = .other
        }

        return VolumeKeyEvent(
            keyCode: keyCode,
            state: state,
            isRepeat: isRepeat,
            modifiers: BrightnessKeyMapper.extractModifiers(from: flags)
        )
    }
}
