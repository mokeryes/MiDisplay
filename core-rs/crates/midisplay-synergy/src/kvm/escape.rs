//! M5 `3xEsc` Emergency Reclaim Detector, `"MIDS"` Self-Injection Loopback Filter,
//! and Phase 5 `< 1 ms` Human Preemption Trigger Detector (RUST_CORE_SPEC §6.3.3, §9.1.2).

use crate::kvm::protocol::MD_SELF_INJECTED_MAGIC;
use crate::HidUsage;
use midisplay_proto::ActorKind;

/// Sliding window for `3×Esc` emergency reclaim (800 ms in microseconds).
pub const EMERGENCY_ESCAPE_WINDOW_US: i64 = 800_000;

/// Number of distinct physical `Esc` key-down presses required within the window.
pub const EMERGENCY_ESCAPE_PRESS_COUNT: usize = 3;

/// USB HID Page `0x07` usage code for `Escape`.
pub const HID_USAGE_ESCAPE: u16 = 0x0029;

/// `LocalHidEvent.flags` bit 0: event carries `"MIDS"` self-injected tag.
pub const LOCAL_HID_FLAG_SELF_INJECTED: u32 = 1u32 << 0;

/// `LocalHidEvent.flags` bit 1: smooth / continuous touchpad scroll event.
pub const LOCAL_HID_FLAG_TOUCHPAD_SMOOTH: u32 = 1u32 << 1;

/// `LocalHidEvent.flags` bit 2: captured from an elevated / Winlogon desktop.
pub const LOCAL_HID_FLAG_ELEVATED_DESKTOP: u32 = 1u32 << 2;

/// `LocalHidEvent.flags` bit 3: OS keyboard auto-repeat event.
pub const LOCAL_HID_FLAG_KEY_REPEAT: u32 = 1u32 << 3;

/// `LocalHidEvent.kind` constants mirroring C ABI `MdLocalHidEvent`.
pub const LOCAL_HID_KIND_MOUSE_MOVE_ABS: u8 = 1;
pub const LOCAL_HID_KIND_MOUSE_MOVE_REL: u8 = 2;
pub const LOCAL_HID_KIND_MOUSE_BTN: u8 = 3;
pub const LOCAL_HID_KIND_WHEEL: u8 = 4;
pub const LOCAL_HID_KIND_KEY_DOWN: u8 = 5;
pub const LOCAL_HID_KIND_KEY_UP: u8 = 6;

/// Zero-allocation sliding-window detector for `3×Esc` emergency reclaim within `800_000 µs`.
///
/// Strictly ignores OS key auto-repeat events (`is_repeat == true`) so holding `Esc` down
/// never falsely triggers emergency reclaim; resets immediately after triggering.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct EmergencyEscapeDetector {
    press_timestamps_us: [i64; EMERGENCY_ESCAPE_PRESS_COUNT],
    count: usize,
}

impl EmergencyEscapeDetector {
    #[inline]
    pub const fn new() -> Self {
        Self {
            press_timestamps_us: [0; EMERGENCY_ESCAPE_PRESS_COUNT],
            count: 0,
        }
    }

    /// Processes a physical keyboard event. Returns `true` if this press completes 3 distinct
    /// physical `Esc` (`HID 0x29`) key-downs within `800_000 µs`, resetting state on trigger.
    pub fn on_key_event(
        &mut self,
        hid_usage: HidUsage,
        is_down: bool,
        is_repeat: bool,
        now_mono_us: i64,
    ) -> bool {
        if hid_usage.0 != HID_USAGE_ESCAPE || !is_down || is_repeat {
            return false;
        }

        // Drop timestamps that fall outside the 800 ms sliding window (or ahead of clock).
        let mut kept = [0i64; EMERGENCY_ESCAPE_PRESS_COUNT];
        let mut kept_len = 0usize;
        for &ts in &self.press_timestamps_us[..self.count] {
            if now_mono_us >= ts
                && now_mono_us.saturating_sub(ts) <= EMERGENCY_ESCAPE_WINDOW_US
                && kept_len < EMERGENCY_ESCAPE_PRESS_COUNT - 1
            {
                kept[kept_len] = ts;
                kept_len += 1;
            } else if now_mono_us >= ts
                && now_mono_us.saturating_sub(ts) <= EMERGENCY_ESCAPE_WINDOW_US
                && kept_len == EMERGENCY_ESCAPE_PRESS_COUNT - 1
            {
                // Keep the most recent (EMERGENCY_ESCAPE_PRESS_COUNT - 1) timestamps.
                kept[0] = kept[1];
                kept[1] = ts;
            }
        }

        kept[kept_len] = now_mono_us;
        kept_len += 1;
        self.press_timestamps_us = kept;
        self.count = kept_len;

        if self.count >= EMERGENCY_ESCAPE_PRESS_COUNT
            && self.press_timestamps_us[EMERGENCY_ESCAPE_PRESS_COUNT - 1]
                .saturating_sub(self.press_timestamps_us[0])
                <= EMERGENCY_ESCAPE_WINDOW_US
        {
            self.reset();
            return true;
        }

        false
    }

    /// Returns the number of recent distinct `Esc` presses currently tracked in the window.
    #[inline]
    pub const fn recent_press_count(&self) -> usize {
        self.count
    }

    /// Resets all tracked `Esc` press timestamps.
    #[inline]
    pub fn reset(&mut self) {
        self.press_timestamps_us = [0; EMERGENCY_ESCAPE_PRESS_COUNT];
        self.count = 0;
    }
}

/// Checks whether a `flags` field or raw 32-bit OS event tag carries the `"MIDS"` self-injected
/// loopback marker (`MD_SELF_INJECTED_MAGIC` or `LOCAL_HID_FLAG_SELF_INJECTED`).
///
/// Self-injected events MUST always pass through untouched and never be re-enqueued or
/// treated as human preemption input.
#[inline]
pub const fn is_self_injected(flags_or_magic: u32) -> bool {
    flags_or_magic == MD_SELF_INJECTED_MAGIC
        || (flags_or_magic & LOCAL_HID_FLAG_SELF_INJECTED) != 0
}

/// 64-bit convenience overload for macOS `CGEventSourceUserData` / Windows `dwExtraInfo`.
#[inline]
pub const fn is_self_injected_tag64(tag: u64) -> bool {
    tag == (MD_SELF_INJECTED_MAGIC as u64)
}

/// Evaluates whether a local HID event constitutes a Phase 5 `< 1 ms` human preemption trigger
/// against an active AI Agent lease (RUST_CORE_SPEC §9.1.2).
///
/// Triggers on any non-self-injected human physical:
/// - mouse movement with `|dx| >= 1 || |dy| >= 1`
/// - scroll wheel with non-zero `(dx, dy)`
/// - mouse button down
/// - physical key down (ignoring pure key-up releases)
#[inline]
pub const fn is_human_preemption_trigger(
    kind: u8,
    actor_kind: ActorKind,
    dx: i32,
    dy: i32,
    is_button_down: bool,
    flags: u32,
) -> bool {
    if !matches!(actor_kind, ActorKind::Human) || is_self_injected(flags) {
        return false;
    }
    match kind {
        LOCAL_HID_KIND_MOUSE_MOVE_ABS
        | LOCAL_HID_KIND_MOUSE_MOVE_REL
        | LOCAL_HID_KIND_WHEEL => dx != 0 || dy != 0,
        LOCAL_HID_KIND_MOUSE_BTN => is_button_down,
        LOCAL_HID_KIND_KEY_DOWN => true,
        _ => false,
    }
}

/// Coordinate-aware Phase 5 `< 1 ms` human preemption check that additionally detects:
/// - `LOCAL_HID_KIND_MOUSE_MOVE_ABS` position changes `>= 1 px` relative to `last_abs_pos`
///   even when `dx == 0 && dy == 0`
/// - `LOCAL_HID_KIND_WHEEL` non-zero scroll in either `(x, y)` or `(dx, dy)`
#[inline]
#[allow(clippy::too_many_arguments)]
pub const fn is_human_preemption_trigger_with_coords(
    kind: u8,
    actor_kind: ActorKind,
    x: i32,
    y: i32,
    dx: i32,
    dy: i32,
    last_abs_pos: Option<(i32, i32)>,
    is_button_down: bool,
    flags: u32,
) -> bool {
    if !matches!(actor_kind, ActorKind::Human) || is_self_injected(flags) {
        return false;
    }
    match kind {
        LOCAL_HID_KIND_MOUSE_MOVE_ABS => {
            if dx != 0 || dy != 0 {
                true
            } else if let Some((px, py)) = last_abs_pos {
                x != px || y != py
            } else {
                false
            }
        }
        LOCAL_HID_KIND_WHEEL => x != 0 || y != 0 || dx != 0 || dy != 0,
        _ => is_human_preemption_trigger(kind, actor_kind, dx, dy, is_button_down, flags),
    }
}
