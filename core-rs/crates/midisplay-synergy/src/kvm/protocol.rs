//! M5 Symmetric KVM wire codecs (`0x30..=0x35`), `"MDK1"` 1000 Hz mouse micro-frame,
//! and N-node `PooledLedger` state model (RUST_CORE_SPEC §6.3, §9.1).

use crate::{AgentControlLease, KvmPoolMode};
use core::fmt;
use midisplay_proto::{ActorKind, HostId, MAGIC_KVM_V1};
use serde::{Deserialize, Serialize};

/// Self-injected HID event magic tag (`"MIDS"` = `0x4D49_4453`).
pub const MD_SELF_INJECTED_MAGIC: u32 = 0x4D49_4453;

/// Crossed/pooled KVM keepalive heartbeat interval (100 ms in microseconds).
pub const KVM_HEARTBEAT_INTERVAL_US: i64 = 100_000;

/// Anti-stuck-key watchdog timeout (1,500 ms = 15× heartbeat interval).
pub const KVM_WATCHDOG_TIMEOUT_US: i64 = 1_500_000;

/// Maximum number of input records permitted in a single `0x32 KvmInputBatch` frame.
pub const KVM_MAX_BATCH_EVENTS: usize = 128;

/// `0x32` batch flag: timing trailer (`20 + 4 * N` bytes) follows the `N * 12`-byte records.
pub const FLAG_HAS_TIMING_TRAILER: u16 = 0x0001;

/// `0x32` batch flag: Phase 5 AI Agent 8-byte `actor_id_short` extension follows the payload.
/// MUST be `0` for `ActorKind::Human` traffic (0 extra wire bytes).
pub const FLAG_HAS_ACTOR_EXT: u16 = 0x0002;

/// `0x32` batch flag: keepalive frame (may carry 0 events).
pub const FLAG_KEEPALIVE: u16 = 0x0004;

/// `0x32` batch flag: request cross-OS modifier swap.
pub const FLAG_SWAP_CMD_CTRL: u16 = 0x0008;

/// `0x32` batch flag: sender claims or renews `MotionLease`.
pub const FLAG_MOTION_LEASE_CLAIM: u16 = 0x0010;

/// `0x32` batch flag: sender timestamps are synchronized to M2 unified clock.
pub const FLAG_SENDER_CLOCK_SYNCED: u16 = 0x0020;

/// `0x32` batch flag: cursor crossing is armed on remote host.
pub const FLAG_CROSSING_ARMED_ON_REMOTE: u16 = 0x0040;

/// Fixed byte length of `0x32` header (`session_id: u32, count: u16, flags: u16`).
pub const KVM_BATCH_HEADER_SIZE: usize = 8;

/// Fixed byte length of each `0x32` event record (`kind: u8, arg: u8, code: u16, x: i32, y: i32`).
pub const KVM_BATCH_RECORD_SIZE: usize = 12;

/// Fixed header byte length of the optional v2 timing trailer (`base_ts: i64, lease_ts: i64, seq: u32`).
pub const KVM_TIMING_TRAILER_FIXED_SIZE: usize = 20;

/// Fixed byte length of the optional Phase 5 AI Agent extension (`actor_id_short: u64`).
pub const KVM_ACTOR_EXT_SIZE: usize = 8;

/// Fixed byte length of a UDP `"MDK1"` 1000 Hz relative mouse micro-frame.
pub const MDK1_FRAME_SIZE: usize = 34;

/// Fixed byte length of a `0x35 KvmClockSync` packet (`kind: u8, t1: i64, t2: i64, t3: i64`).
pub const KVM_CLOCK_SYNC_SIZE: usize = 25;

/// M5 Symmetric KVM wire message opcodes (`0x30..=0x35`).
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum KvmMsgType {
    KvmCrossEnter = 0x30,
    KvmCrossLeave = 0x31,
    KvmInputBatch = 0x32,
    KvmKeyUpSweep = 0x33,
    KvmControlSync = 0x34,
    KvmClockSync = 0x35,
}

impl KvmMsgType {
    /// Decodes a raw opcode byte into `KvmMsgType`.
    #[inline]
    pub const fn from_u8(v: u8) -> Option<Self> {
        match v {
            0x30 => Some(Self::KvmCrossEnter),
            0x31 => Some(Self::KvmCrossLeave),
            0x32 => Some(Self::KvmInputBatch),
            0x33 => Some(Self::KvmKeyUpSweep),
            0x34 => Some(Self::KvmControlSync),
            0x35 => Some(Self::KvmClockSync),
            _ => None,
        }
    }

    /// Returns the raw wire opcode byte.
    #[inline]
    pub const fn as_u8(self) -> u8 {
        self as u8
    }
}

/// Wire input event kind inside `0x32 KvmInputBatch`.
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum KvmInputEventKind {
    MouseMoveRel = 1,
    MouseMoveAbs = 2,
    MouseButton = 3,
    MouseWheel = 4,
    Key = 5,
    ControlWarp = 6,
    KeyUpSweep = 7,
    CursorVisibility = 8,
}

impl KvmInputEventKind {
    #[inline]
    pub const fn from_u8(v: u8) -> Option<Self> {
        match v {
            1 => Some(Self::MouseMoveRel),
            2 => Some(Self::MouseMoveAbs),
            3 => Some(Self::MouseButton),
            4 => Some(Self::MouseWheel),
            5 => Some(Self::Key),
            6 => Some(Self::ControlWarp),
            7 => Some(Self::KeyUpSweep),
            8 => Some(Self::CursorVisibility),
            _ => None,
        }
    }

    #[inline]
    pub const fn as_u8(self) -> u8 {
        self as u8
    }
}

/// Logical mouse button identifiers shared across all four OSes.
#[repr(u16)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum KvmMouseButton {
    Left = 1,
    Right = 2,
    Middle = 3,
    Back = 4,
    Forward = 5,
}

impl KvmMouseButton {
    pub const ALL: [Self; 5] = [
        Self::Left,
        Self::Right,
        Self::Middle,
        Self::Back,
        Self::Forward,
    ];

    #[inline]
    pub const fn from_u16(v: u16) -> Option<Self> {
        match v {
            1 => Some(Self::Left),
            2 => Some(Self::Right),
            3 => Some(Self::Middle),
            4 => Some(Self::Back),
            5 => Some(Self::Forward),
            _ => None,
        }
    }

    /// Single-bit button mask (`Left = 0x01`, `Right = 0x02`, `Middle = 0x04`, `Back = 0x08`, `Forward = 0x10`).
    #[inline]
    pub const fn bit_mask(self) -> u8 {
        1u8 << ((self as u8) - 1)
    }

    /// Converts a single-bit index (`0..=4`) into a `KvmMouseButton`.
    #[inline]
    pub const fn from_bit_index(bit: u8) -> Option<Self> {
        match bit {
            0 => Some(Self::Left),
            1 => Some(Self::Right),
            2 => Some(Self::Middle),
            3 => Some(Self::Back),
            4 => Some(Self::Forward),
            _ => None,
        }
    }
}

/// Errors produced when encoding or decoding KVM wire frames.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum KvmProtocolError {
    TruncatedHeader { expected: usize, actual: usize },
    TooManyEvents { count: usize, max: usize },
    LengthMismatch { expected: usize, actual: usize },
    UnknownEventKind(u8),
    TimingTrailerCountMismatch { events: usize, offsets: usize },
    InvalidMagic([u8; 4]),
}

impl fmt::Display for KvmProtocolError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::TruncatedHeader { expected, actual } => {
                write!(f, "KVM header truncated: expected >= {expected}, got {actual}")
            }
            Self::TooManyEvents { count, max } => {
                write!(f, "KVM batch event count {count} exceeds max {max}")
            }
            Self::LengthMismatch { expected, actual } => {
                write!(f, "KVM frame byte length mismatch: expected {expected}, got {actual}")
            }
            Self::UnknownEventKind(kind) => write!(f, "unknown KVM input event kind {kind}"),
            Self::TimingTrailerCountMismatch { events, offsets } => {
                write!(
                    f,
                    "KVM timing trailer offset count {offsets} != event count {events}"
                )
            }
            Self::InvalidMagic(m) => write!(f, "invalid MDK1 magic: {m:02x?}"),
        }
    }
}

impl std::error::Error for KvmProtocolError {}

/// Single 12-byte big-endian record inside `0x32 KvmInputBatch`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct KvmInputEvent {
    pub kind: KvmInputEventKind,
    pub arg: u8,
    pub code: u16,
    pub val_x: i32,
    pub val_y: i32,
}

impl KvmInputEvent {
    #[inline]
    pub const fn mouse_move_rel(dx: i32, dy: i32) -> Self {
        Self {
            kind: KvmInputEventKind::MouseMoveRel,
            arg: 0,
            code: 0,
            val_x: dx,
            val_y: dy,
        }
    }

    #[inline]
    pub const fn mouse_move_abs(x: i32, y: i32) -> Self {
        Self {
            kind: KvmInputEventKind::MouseMoveAbs,
            arg: 0,
            code: 0,
            val_x: x,
            val_y: y,
        }
    }

    #[inline]
    pub const fn mouse_button(button: KvmMouseButton, is_down: bool) -> Self {
        Self {
            kind: KvmInputEventKind::MouseButton,
            arg: if is_down { 1 } else { 0 },
            code: button as u16,
            val_x: 0,
            val_y: 0,
        }
    }

    #[inline]
    pub const fn mouse_wheel(dx: i32, dy: i32, is_continuous: bool) -> Self {
        Self {
            kind: KvmInputEventKind::MouseWheel,
            arg: if is_continuous { 1 } else { 0 },
            code: 0,
            val_x: dx,
            val_y: dy,
        }
    }

    #[inline]
    pub const fn key(hid_usage: u16, is_down: bool, is_repeat: bool) -> Self {
        let arg = (if is_down { 0x01 } else { 0x00 }) | (if is_repeat { 0x02 } else { 0x00 });
        Self {
            kind: KvmInputEventKind::Key,
            arg,
            code: hid_usage,
            val_x: 0,
            val_y: 0,
        }
    }

    #[inline]
    pub const fn control_warp(x: i32, y: i32) -> Self {
        Self {
            kind: KvmInputEventKind::ControlWarp,
            arg: 0,
            code: 0,
            val_x: x,
            val_y: y,
        }
    }

    #[inline]
    pub const fn key_up_sweep() -> Self {
        Self {
            kind: KvmInputEventKind::KeyUpSweep,
            arg: 0,
            code: 0,
            val_x: 0,
            val_y: 0,
        }
    }

    #[inline]
    pub const fn is_key_down(&self) -> bool {
        (self.arg & 0x01) != 0
    }

    #[inline]
    pub const fn is_key_repeat(&self) -> bool {
        (self.arg & 0x02) != 0
    }

    #[inline]
    pub const fn is_button_down(&self) -> bool {
        self.arg != 0
    }

    #[inline]
    pub const fn is_continuous_wheel(&self) -> bool {
        (self.arg & 0x01) != 0
    }
}

/// Optional v2 microsecond timing & motion-lease trailer (`20 + 4 * N` bytes).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct KvmInputTimingTrailer {
    pub base_unified_ts_us: i64,
    pub lease_start_unified_ts_us: i64,
    pub first_source_seq: u32,
    pub rel_offset_us: Vec<u32>,
}

impl KvmInputTimingTrailer {
    /// Returns the unified timestamp (µs) of event `index`.
    #[inline]
    pub fn event_unified_ts_us(&self, index: usize) -> i64 {
        let rel = self.rel_offset_us.get(index).copied().unwrap_or(0);
        self.base_unified_ts_us.saturating_add(i64::from(rel))
    }

    /// Returns the per-source monotonic sequence number of event `index`.
    #[inline]
    pub fn event_source_seq(&self, index: usize) -> u32 {
        self.first_source_seq.wrapping_add(index as u32)
    }
}

/// Binary big-endian `0x32 KvmInputBatch` frame.
///
/// Layout:
/// - `8B` header: `[session_id: u32, count: u16, flags: u16]`
/// - `N * 12B` records: `[kind: u8, arg: u8, code: u16, val_x: i32, val_y: i32]`
/// - Optional timing trailer (`20 + 4 * N` B) when `FLAG_HAS_TIMING_TRAILER` is set
/// - Optional AI Agent extension (`8B` `actor_id_short: u64`) when `FLAG_HAS_ACTOR_EXT` is set
///   (guaranteed `0` extra wire bytes for `ActorKind::Human` traffic).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct KvmInputBatch {
    pub session_id: u32,
    pub flags: u16,
    pub events: Vec<KvmInputEvent>,
    pub timing_trailer: Option<KvmInputTimingTrailer>,
    pub actor_id_short: Option<u64>,
}

impl KvmInputBatch {
    /// Creates a human-traffic `0x32` batch (`FLAG_HAS_ACTOR_EXT` strictly 0 -> 0 extra bytes).
    pub fn new_human(
        session_id: u32,
        flags: u16,
        events: Vec<KvmInputEvent>,
        timing_trailer: Option<KvmInputTimingTrailer>,
    ) -> Self {
        let mut effective_flags = flags & !FLAG_HAS_ACTOR_EXT;
        if timing_trailer.is_some() {
            effective_flags |= FLAG_HAS_TIMING_TRAILER;
        } else {
            effective_flags &= !FLAG_HAS_TIMING_TRAILER;
        }
        Self {
            session_id,
            flags: effective_flags,
            events,
            timing_trailer,
            actor_id_short: None,
        }
    }

    /// Creates a Phase 5 AI Agent `0x32` batch (`FLAG_HAS_ACTOR_EXT` set, appends 8B `actor_id_short`).
    pub fn new_ai_agent(
        session_id: u32,
        flags: u16,
        events: Vec<KvmInputEvent>,
        timing_trailer: Option<KvmInputTimingTrailer>,
        actor_id_short: u64,
    ) -> Self {
        let mut effective_flags = flags | FLAG_HAS_ACTOR_EXT;
        if timing_trailer.is_some() {
            effective_flags |= FLAG_HAS_TIMING_TRAILER;
        } else {
            effective_flags &= !FLAG_HAS_TIMING_TRAILER;
        }
        Self {
            session_id,
            flags: effective_flags,
            events,
            timing_trailer,
            actor_id_short: Some(actor_id_short),
        }
    }

    /// Returns the actor kind represented by this batch.
    #[inline]
    pub const fn actor_kind(&self) -> ActorKind {
        if self.actor_id_short.is_some() {
            ActorKind::AiAgent
        } else {
            ActorKind::Human
        }
    }

    /// Encodes the batch into a newly allocated big-endian byte vector.
    pub fn encode(&self) -> Result<Vec<u8>, KvmProtocolError> {
        let mut out = Vec::new();
        self.encode_into(&mut out)?;
        Ok(out)
    }

    /// Encodes the batch into an existing byte buffer (clearing it first).
    pub fn encode_into(&self, out: &mut Vec<u8>) -> Result<(), KvmProtocolError> {
        let count = self.events.len();
        if count > KVM_MAX_BATCH_EVENTS {
            return Err(KvmProtocolError::TooManyEvents {
                count,
                max: KVM_MAX_BATCH_EVENTS,
            });
        }
        if let Some(ref trailer) = self.timing_trailer {
            if trailer.rel_offset_us.len() != count {
                return Err(KvmProtocolError::TimingTrailerCountMismatch {
                    events: count,
                    offsets: trailer.rel_offset_us.len(),
                });
            }
        }

        let mut flags = self.flags;
        if self.timing_trailer.is_some() {
            flags |= FLAG_HAS_TIMING_TRAILER;
        } else {
            flags &= !FLAG_HAS_TIMING_TRAILER;
        }
        if self.actor_id_short.is_some() {
            flags |= FLAG_HAS_ACTOR_EXT;
        } else {
            flags &= !FLAG_HAS_ACTOR_EXT;
        }

        let trailer_len = if self.timing_trailer.is_some() {
            KVM_TIMING_TRAILER_FIXED_SIZE + count * 4
        } else {
            0
        };
        let actor_len = if self.actor_id_short.is_some() {
            KVM_ACTOR_EXT_SIZE
        } else {
            0
        };
        let total = KVM_BATCH_HEADER_SIZE + count * KVM_BATCH_RECORD_SIZE + trailer_len + actor_len;

        out.clear();
        out.reserve(total);

        out.extend_from_slice(&self.session_id.to_be_bytes());
        out.extend_from_slice(&(count as u16).to_be_bytes());
        out.extend_from_slice(&flags.to_be_bytes());

        for ev in &self.events {
            out.push(ev.kind.as_u8());
            out.push(ev.arg);
            out.extend_from_slice(&ev.code.to_be_bytes());
            out.extend_from_slice(&ev.val_x.to_be_bytes());
            out.extend_from_slice(&ev.val_y.to_be_bytes());
        }

        if let Some(ref trailer) = self.timing_trailer {
            out.extend_from_slice(&trailer.base_unified_ts_us.to_be_bytes());
            out.extend_from_slice(&trailer.lease_start_unified_ts_us.to_be_bytes());
            out.extend_from_slice(&trailer.first_source_seq.to_be_bytes());
            for &rel in &trailer.rel_offset_us {
                out.extend_from_slice(&rel.to_be_bytes());
            }
        }

        if let Some(actor_id_short) = self.actor_id_short {
            out.extend_from_slice(&actor_id_short.to_be_bytes());
        }

        Ok(())
    }

    /// Decodes a strictly bounds-checked big-endian `0x32 KvmInputBatch` frame.
    pub fn decode(bytes: &[u8]) -> Result<Self, KvmProtocolError> {
        if bytes.len() < KVM_BATCH_HEADER_SIZE {
            return Err(KvmProtocolError::TruncatedHeader {
                expected: KVM_BATCH_HEADER_SIZE,
                actual: bytes.len(),
            });
        }

        let session_id = u32::from_be_bytes([bytes[0], bytes[1], bytes[2], bytes[3]]);
        let count = usize::from(u16::from_be_bytes([bytes[4], bytes[5]]));
        if count > KVM_MAX_BATCH_EVENTS {
            return Err(KvmProtocolError::TooManyEvents {
                count,
                max: KVM_MAX_BATCH_EVENTS,
            });
        }
        let flags = u16::from_be_bytes([bytes[6], bytes[7]]);
        let has_trailer = (flags & FLAG_HAS_TIMING_TRAILER) != 0;
        let has_actor_ext = (flags & FLAG_HAS_ACTOR_EXT) != 0;

        let records_bytes = count * KVM_BATCH_RECORD_SIZE;
        let trailer_bytes = if has_trailer {
            KVM_TIMING_TRAILER_FIXED_SIZE + count * 4
        } else {
            0
        };
        let actor_bytes = if has_actor_ext {
            KVM_ACTOR_EXT_SIZE
        } else {
            0
        };
        let expected_len = KVM_BATCH_HEADER_SIZE + records_bytes + trailer_bytes + actor_bytes;
        if bytes.len() != expected_len {
            return Err(KvmProtocolError::LengthMismatch {
                expected: expected_len,
                actual: bytes.len(),
            });
        }

        let mut events = Vec::with_capacity(count);
        for i in 0..count {
            let base = KVM_BATCH_HEADER_SIZE + i * KVM_BATCH_RECORD_SIZE;
            let raw_kind = bytes[base];
            let kind = KvmInputEventKind::from_u8(raw_kind)
                .ok_or(KvmProtocolError::UnknownEventKind(raw_kind))?;
            let arg = bytes[base + 1];
            let code = u16::from_be_bytes([bytes[base + 2], bytes[base + 3]]);
            let val_x = i32::from_be_bytes([
                bytes[base + 4],
                bytes[base + 5],
                bytes[base + 6],
                bytes[base + 7],
            ]);
            let val_y = i32::from_be_bytes([
                bytes[base + 8],
                bytes[base + 9],
                bytes[base + 10],
                bytes[base + 11],
            ]);
            events.push(KvmInputEvent {
                kind,
                arg,
                code,
                val_x,
                val_y,
            });
        }

        let mut cursor = KVM_BATCH_HEADER_SIZE + records_bytes;
        let timing_trailer = if has_trailer {
            let base_unified_ts_us = i64::from_be_bytes([
                bytes[cursor],
                bytes[cursor + 1],
                bytes[cursor + 2],
                bytes[cursor + 3],
                bytes[cursor + 4],
                bytes[cursor + 5],
                bytes[cursor + 6],
                bytes[cursor + 7],
            ]);
            let lease_start_unified_ts_us = i64::from_be_bytes([
                bytes[cursor + 8],
                bytes[cursor + 9],
                bytes[cursor + 10],
                bytes[cursor + 11],
                bytes[cursor + 12],
                bytes[cursor + 13],
                bytes[cursor + 14],
                bytes[cursor + 15],
            ]);
            let first_source_seq = u32::from_be_bytes([
                bytes[cursor + 16],
                bytes[cursor + 17],
                bytes[cursor + 18],
                bytes[cursor + 19],
            ]);
            cursor += KVM_TIMING_TRAILER_FIXED_SIZE;
            let mut rel_offset_us = Vec::with_capacity(count);
            for _ in 0..count {
                let rel = u32::from_be_bytes([
                    bytes[cursor],
                    bytes[cursor + 1],
                    bytes[cursor + 2],
                    bytes[cursor + 3],
                ]);
                rel_offset_us.push(rel);
                cursor += 4;
            }
            Some(KvmInputTimingTrailer {
                base_unified_ts_us,
                lease_start_unified_ts_us,
                first_source_seq,
                rel_offset_us,
            })
        } else {
            None
        };

        let actor_id_short = if has_actor_ext {
            let id = u64::from_be_bytes([
                bytes[cursor],
                bytes[cursor + 1],
                bytes[cursor + 2],
                bytes[cursor + 3],
                bytes[cursor + 4],
                bytes[cursor + 5],
                bytes[cursor + 6],
                bytes[cursor + 7],
            ]);
            Some(id)
        } else {
            None
        };

        Ok(Self {
            session_id,
            flags,
            events,
            timing_trailer,
            actor_id_short,
        })
    }
}

/// Compact 34-byte big-endian UDP `"MDK1"` 1000 Hz relative mouse micro-frame (zero heap alloc).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Mdk1MicroFrame {
    pub session_id: u32,
    pub source_short_id: u32,
    pub seq: u32,
    pub unified_ts_us: i64,
    pub dx: i32,
    pub dy: i32,
    pub buttons_mask: u8,
    pub flags: u8,
}

impl Mdk1MicroFrame {
    /// Encodes into a stack-allocated 34-byte big-endian wire array.
    pub fn encode(&self) -> [u8; MDK1_FRAME_SIZE] {
        let mut buf = [0u8; MDK1_FRAME_SIZE];
        buf[0..4].copy_from_slice(&MAGIC_KVM_V1);
        buf[4..8].copy_from_slice(&self.session_id.to_be_bytes());
        buf[8..12].copy_from_slice(&self.source_short_id.to_be_bytes());
        buf[12..16].copy_from_slice(&self.seq.to_be_bytes());
        buf[16..24].copy_from_slice(&self.unified_ts_us.to_be_bytes());
        buf[24..28].copy_from_slice(&self.dx.to_be_bytes());
        buf[28..32].copy_from_slice(&self.dy.to_be_bytes());
        buf[32] = self.buttons_mask;
        buf[33] = self.flags;
        buf
    }

    /// Decodes a 34-byte big-endian `"MDK1"` micro-frame.
    pub fn decode(bytes: &[u8]) -> Result<Self, KvmProtocolError> {
        if bytes.len() != MDK1_FRAME_SIZE {
            return Err(KvmProtocolError::LengthMismatch {
                expected: MDK1_FRAME_SIZE,
                actual: bytes.len(),
            });
        }
        let magic = [bytes[0], bytes[1], bytes[2], bytes[3]];
        if magic != MAGIC_KVM_V1 {
            return Err(KvmProtocolError::InvalidMagic(magic));
        }
        Ok(Self {
            session_id: u32::from_be_bytes([bytes[4], bytes[5], bytes[6], bytes[7]]),
            source_short_id: u32::from_be_bytes([bytes[8], bytes[9], bytes[10], bytes[11]]),
            seq: u32::from_be_bytes([bytes[12], bytes[13], bytes[14], bytes[15]]),
            unified_ts_us: i64::from_be_bytes([
                bytes[16], bytes[17], bytes[18], bytes[19], bytes[20], bytes[21], bytes[22],
                bytes[23],
            ]),
            dx: i32::from_be_bytes([bytes[24], bytes[25], bytes[26], bytes[27]]),
            dy: i32::from_be_bytes([bytes[28], bytes[29], bytes[30], bytes[31]]),
            buttons_mask: bytes[32],
            flags: bytes[33],
        })
    }
}

/// `0x30 KvmCrossEnter` control JSON payload.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct KvmCrossEnterPayload {
    pub session_id: u32,
    pub from_host_id: String,
    pub target_display_key: String,
    pub entry_x: f64,
    pub entry_y: f64,
    pub swap_cmd_ctrl: bool,
    pub ts_ms: i64,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub unified_ts_us: Option<i64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub lease_owner_host_id: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub held_buttons_mask: Option<u8>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub prev_session_id: Option<u32>,
}

/// `0x31 KvmCrossLeave` control JSON payload.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct KvmCrossLeavePayload {
    pub session_id: u32,
    pub return_display_key: String,
    pub return_x: f64,
    pub return_y: f64,
    pub reason: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub unified_ts_us: Option<i64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub lease_owner_host_id: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub held_buttons_mask: Option<u8>,
}

/// `0x33 KvmKeyUpSweep` control JSON payload.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct KvmKeyUpSweepPayload {
    pub session_id: u32,
    pub reason: String,
}

/// `0x34 KvmControlSync` control JSON payload.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct KvmControlSyncPayload {
    pub session_id: u32,
    pub action: String,
    #[serde(default)]
    pub target_display_key: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub active_focus_host_id: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub initiator_host_id: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub lease_owner_host_id: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub lease_start_unified_ts_us: Option<i64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub polling_hz: Option<u16>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub focus_epoch: Option<u64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub reason: Option<String>,
}

/// `0x35 KvmClockSync` 25-byte big-endian ping/pong packet.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct KvmClockSyncPacket {
    pub kind: u8,
    pub t1_us: i64,
    pub t2_us: i64,
    pub t3_us: i64,
}

impl KvmClockSyncPacket {
    pub const KIND_PING: u8 = 0;
    pub const KIND_PONG: u8 = 1;

    pub fn encode(&self) -> [u8; KVM_CLOCK_SYNC_SIZE] {
        let mut buf = [0u8; KVM_CLOCK_SYNC_SIZE];
        buf[0] = self.kind;
        buf[1..9].copy_from_slice(&self.t1_us.to_be_bytes());
        buf[9..17].copy_from_slice(&self.t2_us.to_be_bytes());
        buf[17..25].copy_from_slice(&self.t3_us.to_be_bytes());
        buf
    }

    pub fn decode(bytes: &[u8]) -> Result<Self, KvmProtocolError> {
        if bytes.len() != KVM_CLOCK_SYNC_SIZE {
            return Err(KvmProtocolError::LengthMismatch {
                expected: KVM_CLOCK_SYNC_SIZE,
                actual: bytes.len(),
            });
        }
        Ok(Self {
            kind: bytes[0],
            t1_us: i64::from_be_bytes([
                bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7], bytes[8],
            ]),
            t2_us: i64::from_be_bytes([
                bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15],
                bytes[16],
            ]),
            t3_us: i64::from_be_bytes([
                bytes[17], bytes[18], bytes[19], bytes[20], bytes[21], bytes[22], bytes[23],
                bytes[24],
            ]),
        })
    }
}

/// N-node leaderless Symmetric KVM pool ledger (RUST_CORE_SPEC §6.3.1).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PooledLedger {
    pub mode: KvmPoolMode,
    pub active_focus_host_id: HostId,
    pub initiator_host_id: HostId,
    pub focus_epoch: u64,
    pub active_agent_lease: Option<AgentControlLease>,
}

impl PooledLedger {
    /// Initializes a ledger in `KvmPoolMode::Locked` focused on `local_host_id`.
    pub fn new(local_host_id: HostId) -> Self {
        Self {
            mode: KvmPoolMode::Locked,
            active_focus_host_id: local_host_id.clone(),
            initiator_host_id: local_host_id,
            focus_epoch: 0,
            active_agent_lease: None,
        }
    }

    /// Updates pool mode and advances `focus_epoch`.
    pub fn set_mode(&mut self, mode: KvmPoolMode, initiator: HostId) {
        self.mode = mode;
        self.initiator_host_id = initiator;
        self.focus_epoch = self.focus_epoch.saturating_add(1);
    }

    /// Transitions active input focus to `target_host_id` and advances `focus_epoch`.
    pub fn set_focus(&mut self, target_host_id: HostId, initiator: HostId) {
        self.active_focus_host_id = target_host_id;
        self.initiator_host_id = initiator;
        self.focus_epoch = self.focus_epoch.saturating_add(1);
    }
}
