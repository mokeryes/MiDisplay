//! M5 Symmetric KVM pure-Rust Sans-IO Engine, 4-OS USB HID Key Map, and Phase 5
//! AI Agent `< 1 ms` Preemption Hooks.

pub mod arbitration;
pub mod engine;
pub mod escape;
pub mod hid_map;
pub mod keyboard;
pub mod polling;
pub mod protocol;

#[cfg(test)]
mod tests;

pub use arbitration::{
    compare_host_priority, os_priority_tier, HostPriorityRank, MotionDecision, MotionLeaseArbiter,
    SourceMonotonicClamper, SymmetricArbitrationKey, MONOTONIC_RESET_JUMP_US,
    MOTION_LEASE_IDLE_TIMEOUT_US, RACE_WINDOW_MARGIN_US, RACE_WINDOW_MAX_US, RACE_WINDOW_MIN_US,
};
pub use engine::{
    HookDisposition, KvmOutboundEvent, KvmSnapshotSummary, LocalHidEvent, LocalHidOutcome,
    RemoteKvmEvent, SymmetricKvmEngine, DEFAULT_EPSILON_STEP_US, INJECT_KIND_CURSOR_VIS,
    INJECT_KIND_KEY_UP_SWEEP, INJECT_KIND_MOUSE_BTN, INJECT_KIND_MOVE_ABS_WARP,
    INJECT_KIND_MOVE_REL, INJECT_KIND_WHEEL, INJECT_QUEUE_HARD_CAP, INJECT_QUEUE_INITIAL_CAPACITY,
    OUTBOUND_QUEUE_HARD_CAP, OUTBOUND_QUEUE_INITIAL_CAPACITY,
};
pub use escape::{
    is_human_preemption_trigger, is_human_preemption_trigger_with_coords, is_self_injected,
    is_self_injected_tag64, EmergencyEscapeDetector, EMERGENCY_ESCAPE_PRESS_COUNT,
    EMERGENCY_ESCAPE_WINDOW_US, HID_USAGE_ESCAPE, LOCAL_HID_FLAG_ELEVATED_DESKTOP,
    LOCAL_HID_FLAG_KEY_REPEAT, LOCAL_HID_FLAG_SELF_INJECTED, LOCAL_HID_FLAG_TOUCHPAD_SMOOTH,
    LOCAL_HID_KIND_KEY_DOWN, LOCAL_HID_KIND_KEY_UP, LOCAL_HID_KIND_MOUSE_BTN,
    LOCAL_HID_KIND_MOUSE_MOVE_ABS, LOCAL_HID_KIND_MOUSE_MOVE_REL, LOCAL_HID_KIND_WHEEL,
};
pub use hid_map::{
    hid_from_linux_evdev, hid_from_macos_keycode, hid_from_ohos_keycode,
    hid_from_windows_scancode, hid_from_windows_vk, linux_evdev_from_hid, macos_keycode_from_hid,
    mapping_from_hid, ohos_keycode_from_hid, windows_key_from_hid, HidKeyMapping, WindowsKeySpec,
    HID_KEY_TABLE,
};
pub use keyboard::{
    is_hid_modifier, map_peer_modifier_usage, HidBitSet256, KeyMergeEntry, KeyMergeOutcome,
    KeySourceId, KeyTransition, ModifierMapMode, PerSourceKeyTracker, UnifiedKeyMergeQueue,
    CO_ACTIVE_WINDOW_US, HID_MOD_LEFT_ALT, HID_MOD_LEFT_CTRL, HID_MOD_LEFT_GUI, HID_MOD_LEFT_SHIFT,
    HID_MOD_RIGHT_ALT, HID_MOD_RIGHT_CTRL, HID_MOD_RIGHT_GUI, HID_MOD_RIGHT_SHIFT,
    HOLD_SAFETY_MARGIN_US, HOLD_WINDOW_MAX_US, HOLD_WINDOW_MIN_US, INJECT_KIND_KEY_HID,
    MAX_QUEUE_DEPTH,
};
pub use polling::{
    AdaptivePollingController, CoalescedWheel, MouseMotionCoalescer, PollingTier, WheelCoalescer,
    DIRECT_1000HZ_RTT_THRESHOLD_US, DOWNGRADE_RTT_THRESHOLD_US, UPGRADE_STABLE_WINDOW_US,
    WHEEL_COALESCE_WINDOW_US, WHEEL_MAX_DISCRETE_NOTCHES, WHEEL_MAX_DISCRETE_UNITS,
    WHEEL_UNITS_PER_NOTCH, WIFI_500HZ_RTT_THRESHOLD_US,
};
pub use protocol::{
    KvmClockSyncPacket, KvmControlSyncPayload, KvmCrossEnterPayload, KvmCrossLeavePayload,
    KvmInputBatch, KvmInputEvent, KvmInputEventKind, KvmInputTimingTrailer, KvmKeyUpSweepPayload,
    KvmMouseButton, KvmMsgType, KvmProtocolError, Mdk1MicroFrame, PooledLedger,
    FLAG_CROSSING_ARMED_ON_REMOTE, FLAG_HAS_ACTOR_EXT, FLAG_HAS_TIMING_TRAILER, FLAG_KEEPALIVE,
    FLAG_MOTION_LEASE_CLAIM, FLAG_SENDER_CLOCK_SYNCED, FLAG_SWAP_CMD_CTRL, KVM_ACTOR_EXT_SIZE,
    KVM_BATCH_HEADER_SIZE, KVM_BATCH_RECORD_SIZE, KVM_CLOCK_SYNC_SIZE, KVM_HEARTBEAT_INTERVAL_US,
    KVM_MAX_BATCH_EVENTS, KVM_TIMING_TRAILER_FIXED_SIZE, KVM_WATCHDOG_TIMEOUT_US, MDK1_FRAME_SIZE,
    MD_SELF_INJECTED_MAGIC,
};
