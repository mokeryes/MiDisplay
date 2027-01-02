//! Frozen C99 ABI types, constants, enums, and compile-time size/alignment assertions
//! (RUST_CORE_SPEC §7.1 + Closure 1 & Closure 3).

use core::ffi::{c_char, c_void};
use core::mem::{align_of, size_of};

/// Frozen C ABI version (`0x00010000`).
pub const MD_CORE_ABI_VERSION: u32 = 0x0001_0000;
/// Magic tag (`"MIDS"`) marking self-injected HID events.
pub const MD_SELF_INJECTED_MAGIC: u64 = 0x4D49_4453;
/// Maximum simultaneous peer hosts in a control mesh.
pub const MD_MAX_HOSTS: u32 = 8;
/// Maximum registered local audio endpoints.
pub const MD_MAX_AUDIO_ENDPOINTS: u32 = 16;
/// Maximum concurrent file transfers tracked in snapshot.
pub const MD_MAX_TRANSFERS: u32 = 8;

/// Bitmask extracting `MdIntentOrigin` from `MdIntent.flags`.
pub const MD_INTENT_ORIGIN_MASK: u32 = 0x0000_0003;
/// Flag bit indicating explicit local human confirmation.
pub const MD_INTENT_FLAG_USER_CONFIRMED: u32 = 1u32 << 8;
/// Flag bit indicating dry-run validation without mutating state.
pub const MD_INTENT_FLAG_DRY_RUN: u32 = 1u32 << 9;
/// Flag bit indicating CLI origin on control-plane intents (does not alter `MD_INTENT_ORIGIN_MASK`).
pub const MD_INTENT_FLAG_CLI_ORIGIN: u32 = 1u32 << 10;

/// FFI status codes (`#[repr(i32)]` matching C `int` width).
#[repr(i32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MdStatus {
    MdOk = 0,
    MdErrInvalidArg = -1,
    MdErrNotInitialized = -2,
    MdErrBufferTooSmall = -3,
    MdErrPermissionDenied = -4,
    MdErrBusy = -5,
    MdErrIo = -6,
    MdErrProto = -7,
    MdErrInternalPanic = -99,
}

/// Disposition returned by 1000 Hz KVM local HID hook callback.
#[repr(i32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MdHookDisposition {
    MdHookPassThrough = 0,
    MdHookSwallow = 1,
}

/// Actor identity class (`Human = 0` always preempts `AiAgent = 1`).
#[repr(i32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MdActorKind {
    MdActorHuman = 0,
    MdActorAiAgent = 1,
}

/// Zero-trust per-device AI Agent authorization level.
#[repr(i32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MdAgentAuthLevel {
    MdAgentAuthOff = 0,
    MdAgentAuthObserveOnly = 1,
    MdAgentAuthInteractive = 2,
}

/// AI Agent session lifecycle state reported in `MdCoreSnapshotPod`.
#[repr(i32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MdAgentSessionState {
    MdAgentIdle = 0,
    MdAgentObserveOnly = 1,
    MdAgentActive = 2,
    MdAgentPausedByHuman = 3,
    MdAgentAwaitingConfirm = 4,
}

/// Origin encoded in `MdIntent.flags & MD_INTENT_ORIGIN_MASK` (Closure 1).
#[repr(u32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MdIntentOrigin {
    MdIntentOriginLocalUi = 0,
    MdIntentOriginRemotePeer = 1,
    MdIntentOriginAiAgent = 2,
    MdIntentOriginSystem = 3,
}

/// Append-only control-plane intent kind discriminant (Closure 1).
#[repr(u32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MdIntentKind {
    MdIntentNoopPing = 0x0000,
    MdIntentRequestSnapshot = 0x0001,
    MdIntentClockSample = 0x0002,
    MdIntentPeerConnect = 0x0100,
    MdIntentPeerDisconnect = 0x0101,
    MdIntentPeerPairApprove = 0x0102,
    MdIntentPeerUnpair = 0x0103,
    MdIntentAudioSetSyncGroup = 0x0200,
    MdIntentAudioSetEndpointGain = 0x0201,
    MdIntentAudioSetEndpointMute = 0x0202,
    MdIntentAudioSetCalibratedOffset = 0x0203,
    MdIntentKvmSetPoolMode = 0x0300,
    MdIntentKvmFocusHost = 0x0301,
    MdIntentKvmSetPollingRate = 0x0302,
    MdIntentClipboardSetEnabled = 0x0400,
    MdIntentFileTransferCancel = 0x0401,
    MdIntentDisplayApplyTopology = 0x0500,
    MdIntentDisplayDdcSetVcp = 0x0501,
    MdIntentDisplaySetCalibrationActive = 0x0502,
    MdIntentAgentSetAuthLevel = 0x0600,
    MdIntentAgentPauseSession = 0x0601,
    MdIntentAgentResumeSession = 0x0602,
    MdIntentAgentRevokeSession = 0x0603,
}

/// Owned byte slice allocated by Rust; must be freed via `md_core_free_slice`.
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct MdByteSlice {
    pub ptr: *mut u8,
    pub len: usize,
    pub cap: usize,
}

impl Default for MdByteSlice {
    fn default() -> Self {
        Self {
            ptr: core::ptr::null_mut(),
            len: 0,
            cap: 0,
        }
    }
}

/// Core runtime initialization configuration (pointers borrowed for duration of `md_core_create`).
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct MdCoreConfig {
    pub abi_version: u32,
    pub host_id_utf8: *const c_char,
    pub host_name_utf8: *const c_char,
    pub os_tag_utf8: *const c_char,
    pub data_dir_utf8: *const c_char,
    pub capability_flags: u64,
    pub discovery_udp_port: u16,
    pub control_tcp_port: u16,
    pub bulk_tcp_port: u16,
    pub media_udp_port: u16,
    pub agent_auth_level: u8,
    pub _reserved: [u8; 5],
}

pub type MdSnapshotNotifyFn = Option<extern "C" fn(user_data: *mut c_void, new_generation: u64)>;
pub type MdInjectWakeFn = Option<extern "C" fn(user_data: *mut c_void)>;
pub type MdLogFn = Option<
    extern "C" fn(
        user_data: *mut c_void,
        level: u8,
        domain: *const c_char,
        msg: *const c_char,
    ),
>;
pub type MdSocketQosFn =
    Option<extern "C" fn(user_data: *mut c_void, raw_socket: u64, dscp: u8) -> i32>;
pub type MdHostMonoUsOverrideFn = Option<extern "C" fn(user_data: *mut c_void) -> i64>;

/// Versioned extensible platform callback vtable (`struct_size = sizeof(MdShellVTable)`).
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct MdShellVTable {
    pub struct_size: usize,
    pub seal_secret: Option<
        extern "C" fn(
            user_data: *mut c_void,
            plain: *const u8,
            plain_len: usize,
            out_sealed: *mut MdByteSlice,
        ) -> i32,
    >,
    pub unseal_secret: Option<
        extern "C" fn(
            user_data: *mut c_void,
            sealed: *const u8,
            sealed_len: usize,
            out_plain: *mut MdByteSlice,
        ) -> i32,
    >,
    pub ddc_execute: Option<
        extern "C" fn(
            user_data: *mut c_void,
            display_key_utf8: *const c_char,
            vcp_code: u8,
            value: u16,
        ) -> i32,
    >,
    pub clipboard_write: Option<
        extern "C" fn(
            user_data: *mut c_void,
            mime_utf8: *const c_char,
            bytes: *const u8,
            len: usize,
        ) -> i32,
    >,
}

/// Host callback table registered during `md_core_create`.
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct MdCoreCallbacks {
    pub user_data: *mut c_void,
    pub on_snapshot_changed: MdSnapshotNotifyFn,
    pub on_inject_ready: MdInjectWakeFn,
    pub on_log: MdLogFn,
    pub apply_socket_qos: MdSocketQosFn,
    pub now_mono_us_override: MdHostMonoUsOverrideFn,
    pub shell_vtable: *const MdShellVTable,
}

impl Default for MdCoreCallbacks {
    fn default() -> Self {
        Self {
            user_data: core::ptr::null_mut(),
            on_snapshot_changed: None,
            on_inject_ready: None,
            on_log: None,
            apply_socket_qos: None,
            now_mono_us_override: None,
            shell_vtable: core::ptr::null(),
        }
    }
}

/// 1000 Hz local physical HID event passed to `md_kvm_on_local_hid_event` (32 bytes).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct MdLocalHidEvent {
    pub kind: u8,
    pub actor_kind: u8,
    pub hid_usage: u16,
    pub x: i32,
    pub y: i32,
    pub dx: i32,
    pub dy: i32,
    pub flags: u32,
    pub host_mono_us: i64,
}

/// Synthetic HID event popped by host injector (32 bytes).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct MdInjectEvent {
    pub kind: u8,
    pub actor_kind: u8,
    pub hid_usage: u16,
    pub param1: i32,
    pub param2: i32,
    pub param3: i32,
    pub flags: u32,
    pub _reserved: u32,
    pub actor_id_short: u64,
}

/// Result returned by lock-free RT audio render mixer (12 bytes).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct MdRenderResult {
    pub frames_written: u32,
    pub sync_error_us: i32,
    pub sync_mode_active: u8,
    pub underrun_occurred: u8,
    pub _reserved: u16,
}

/// Real-time + network audio endpoint telemetry snapshot (80 bytes).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct MdAudioEndpointTelemetry {
    pub rendered_frames: u64,
    pub underrun_callbacks: u64,
    pub plc_frames: u64,
    pub late_drops: u64,
    pub overrun_drops: u64,
    pub remote_enqueue_rejects: u64,
    pub jitter_us: u32,
    pub net_p99_us: u32,
    pub sync_error_us: i32,
    pub active_buffered_frames: u32,
    pub rx_packets: u64,
    pub lost_packets: u64,
}

/// Fixed-size Phase 5 AI Agent session summary embedded in `MdCoreSnapshotPod` (152 bytes).
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MdActiveAgentSessionSummary {
    pub state: u8,
    pub auth_level: u8,
    pub _pad: u16,
    pub action_count: u32,
    pub last_action_mono_us: i64,
    pub agent_name: [c_char; 32],
    pub target_host_id: [c_char; 40],
    pub target_display_key: [c_char; 64],
}

impl Default for MdActiveAgentSessionSummary {
    fn default() -> Self {
        Self {
            state: 0,
            auth_level: 0,
            _pad: 0,
            action_count: 0,
            last_action_mono_us: 0,
            agent_name: [0; 32],
            target_host_id: [0; 40],
            target_display_key: [0; 64],
        }
    }
}

/// Control-plane POD snapshot header (32 bytes).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct MdCoreSnapshotHeader {
    pub generation: u64,
    pub connected_peer_count: u32,
    pub active_transfer_count: u32,
    pub kvm_pool_mode: u8,
    pub audio_sync_group_active: u8,
    pub kvm_polling_rate_hz: u16,
    pub worst_audio_sync_err_us: i32,
    pub min_peer_rtt_us: i32,
    pub _reserved: u32,
}

/// Complete pointer-free POD snapshot for zero-alloc tray/WM_COPYDATA consumption (240 bytes).
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MdCoreSnapshotPod {
    pub header: MdCoreSnapshotHeader,
    pub active_focus_host_id: [c_char; 40],
    pub remote_file_armed: u8,
    pub clipboard_sync_enabled: u8,
    pub screen_calibration_active: u8,
    pub _pad: u8,
    pub remote_file_item_count: u32,
    pub remote_file_known_bytes: u64,
    pub active_agent_session: MdActiveAgentSessionSummary,
}

impl Default for MdCoreSnapshotPod {
    fn default() -> Self {
        Self {
            header: MdCoreSnapshotHeader::default(),
            active_focus_host_id: [0; 40],
            remote_file_armed: 0,
            clipboard_sync_enabled: 0,
            screen_calibration_active: 0,
            _pad: 0,
            remote_file_item_count: 0,
            remote_file_known_bytes: 0,
            active_agent_session: MdActiveAgentSessionSummary::default(),
        }
    }
}

/// Unidirectional control-plane intent command passed to `md_core_dispatch_intent`.
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct MdIntent {
    pub kind: u32,
    pub flags: u32,
    pub int_arg0: i64,
    pub int_arg1: i64,
    pub payload_ptr: *const u8,
    pub payload_len: usize,
}

impl Default for MdIntent {
    fn default() -> Self {
        Self {
            kind: 0,
            flags: 0,
            int_arg0: 0,
            int_arg1: 0,
            payload_ptr: core::ptr::null(),
            payload_len: 0,
        }
    }
}

// Compile-time ABI size and alignment assertions (Closure 3).
const _: () = {
    assert!(size_of::<MdLocalHidEvent>() == 32);
    assert!(align_of::<MdLocalHidEvent>() == 8);
    assert!(size_of::<MdInjectEvent>() == 32);
    assert!(align_of::<MdInjectEvent>() == 8);
    assert!(size_of::<MdRenderResult>() == 12);
    assert!(align_of::<MdRenderResult>() == 4);
    assert!(size_of::<MdAudioEndpointTelemetry>() == 80);
    assert!(align_of::<MdAudioEndpointTelemetry>() == 8);
    assert!(size_of::<MdActiveAgentSessionSummary>() == 152);
    assert!(align_of::<MdActiveAgentSessionSummary>() == 8);
    assert!(size_of::<MdCoreSnapshotHeader>() == 32);
    assert!(align_of::<MdCoreSnapshotHeader>() == 8);
    assert!(size_of::<MdCoreSnapshotPod>() == 240);
    assert!(align_of::<MdCoreSnapshotPod>() == 8);
};
