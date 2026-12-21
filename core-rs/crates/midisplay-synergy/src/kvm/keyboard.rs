//! M5 `UnifiedKeyMergeQueue` (0 ms single-keyboard fast path + multi-keyboard watermark
//! merge) and `PerSourceKeyTracker` (256-bit HID bitmaps, modifier OR ref-count, cross-OS
//! modifier mapping, and 1,500 ms anti-stuck-key watchdog).

use crate::kvm::arbitration::{SourceMonotonicClamper, SymmetricArbitrationKey};
use crate::kvm::protocol::{KVM_WATCHDOG_TIMEOUT_US, MD_SELF_INJECTED_MAGIC};
use crate::{HidUsage, HostOsKind, InjectEvent};
use midisplay_proto::{ActorId, ActorKind, HostId};

/// Co-active detection window (500 ms in microseconds).
pub const CO_ACTIVE_WINDOW_US: i64 = 500_000;

/// Minimum watermark hold window for co-active keyboards (2 ms in microseconds).
pub const HOLD_WINDOW_MIN_US: i64 = 2_000;

/// Maximum watermark hold window for co-active keyboards (8 ms in microseconds).
pub const HOLD_WINDOW_MAX_US: i64 = 8_000;

/// Safety margin added to `max_rtt_us / 2` for watermark hold computation (1.5 ms).
pub const HOLD_SAFETY_MARGIN_US: i64 = 1_500;

/// Maximum buffered queue depth before oldest entries are force-drained.
pub const MAX_QUEUE_DEPTH: usize = 64;

/// InjectEvent `kind` discriminant for KeyHid (matches `MdInjectEvent`).
pub const INJECT_KIND_KEY_HID: u8 = 5;

/// USB HID Page 0x07 modifier usage range (`0xE0..=0xE7`).
pub const HID_MOD_LEFT_CTRL: u16 = 0x00E0;
pub const HID_MOD_LEFT_SHIFT: u16 = 0x00E1;
pub const HID_MOD_LEFT_ALT: u16 = 0x00E2;
pub const HID_MOD_LEFT_GUI: u16 = 0x00E3;
pub const HID_MOD_RIGHT_CTRL: u16 = 0x00E4;
pub const HID_MOD_RIGHT_SHIFT: u16 = 0x00E5;
pub const HID_MOD_RIGHT_ALT: u16 = 0x00E6;
pub const HID_MOD_RIGHT_GUI: u16 = 0x00E7;

/// Identifies an independent keyboard input source `(host_id, actor_id)`.
#[derive(Clone, Debug, PartialEq, Eq, Hash)]
pub struct KeySourceId {
    pub host_id: HostId,
    pub actor_id: ActorId,
}

impl KeySourceId {
    #[inline]
    pub fn human(host_id: HostId) -> Self {
        Self {
            host_id,
            actor_id: ActorId::HUMAN,
        }
    }

    #[inline]
    pub fn new(host_id: HostId, actor_id: ActorId) -> Self {
        Self { host_id, actor_id }
    }
}

/// Returns `true` if `usage` is one of the 8 USB HID Page `0x07` modifier keys (`0xE0..=0xE7`).
#[inline]
pub const fn is_hid_modifier(usage: HidUsage) -> bool {
    usage.0 >= HID_MOD_LEFT_CTRL && usage.0 <= HID_MOD_RIGHT_GUI
}

/// Cross-OS modifier mapping strategy.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub enum ModifierMapMode {
    /// Homogeneous OS unchanged; heterogeneous `Mac <-> non-Mac` swaps `Alt (0xE2/0xE6) <-> Gui (0xE3/0xE7)`.
    #[default]
    AutoByOs,
    /// Explicitly swaps `Alt (0xE2/0xE6) <-> Gui (0xE3/0xE7)`.
    SwapAltGui,
    /// Optional `Cmd (0xE3/0xE7) <-> Ctrl (0xE0/0xE4)` mapping across heterogeneous OSes.
    SwapCmdCtrl,
    /// Disables all modifier remapping.
    Passthrough,
}

/// Maps peer USB HID modifier usages across homogeneous/heterogeneous OS pairs.
///
/// - Homogeneous OS (`source_os == target_os`) in `AutoByOs` / `SwapCmdCtrl`: unchanged.
/// - Heterogeneous (`MacOs <-> Windows` etc.) in `AutoByOs`: swaps `Alt (0xE2/0xE6) <-> Gui (0xE3/0xE7)`.
/// - Optional `SwapCmdCtrl` mode across heterogeneous OSes: swaps `Ctrl (0xE0/0xE4) <-> Gui (0xE3/0xE7)`.
#[inline]
pub const fn map_peer_modifier_usage(
    usage: HidUsage,
    source_os: HostOsKind,
    target_os: HostOsKind,
    mode: ModifierMapMode,
) -> HidUsage {
    match mode {
        ModifierMapMode::Passthrough => usage,
        ModifierMapMode::SwapAltGui => swap_alt_gui(usage),
        ModifierMapMode::AutoByOs => {
            if matches!(
                (source_os, target_os),
                (HostOsKind::MacOs, HostOsKind::MacOs)
                    | (HostOsKind::Windows, HostOsKind::Windows)
                    | (HostOsKind::Linux, HostOsKind::Linux)
                    | (HostOsKind::Ohos, HostOsKind::Ohos)
            ) {
                usage
            } else if matches!(source_os, HostOsKind::MacOs)
                || matches!(target_os, HostOsKind::MacOs)
            {
                swap_alt_gui(usage)
            } else {
                usage
            }
        }
        ModifierMapMode::SwapCmdCtrl => {
            if matches!(
                (source_os, target_os),
                (HostOsKind::MacOs, HostOsKind::MacOs)
                    | (HostOsKind::Windows, HostOsKind::Windows)
                    | (HostOsKind::Linux, HostOsKind::Linux)
                    | (HostOsKind::Ohos, HostOsKind::Ohos)
            ) {
                usage
            } else {
                swap_cmd_ctrl(usage)
            }
        }
    }
}

#[inline]
const fn swap_alt_gui(usage: HidUsage) -> HidUsage {
    match usage.0 {
        HID_MOD_LEFT_ALT => HidUsage(HID_MOD_LEFT_GUI),
        HID_MOD_LEFT_GUI => HidUsage(HID_MOD_LEFT_ALT),
        HID_MOD_RIGHT_ALT => HidUsage(HID_MOD_RIGHT_GUI),
        HID_MOD_RIGHT_GUI => HidUsage(HID_MOD_RIGHT_ALT),
        _ => usage,
    }
}

#[inline]
const fn swap_cmd_ctrl(usage: HidUsage) -> HidUsage {
    match usage.0 {
        HID_MOD_LEFT_CTRL => HidUsage(HID_MOD_LEFT_GUI),
        HID_MOD_LEFT_GUI => HidUsage(HID_MOD_LEFT_CTRL),
        HID_MOD_RIGHT_CTRL => HidUsage(HID_MOD_RIGHT_GUI),
        HID_MOD_RIGHT_GUI => HidUsage(HID_MOD_RIGHT_CTRL),
        _ => usage,
    }
}

// ---------------------------------------------------------------------------
// Zero-Heap-Allocation 256-bit USB HID Bitmap
// ---------------------------------------------------------------------------

/// Zero-heap-allocation 256-bit USB HID Page `0x07` held-key bitmap (`[u64; 4]`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct HidBitSet256 {
    words: [u64; 4],
}

impl HidBitSet256 {
    #[inline]
    pub const fn new() -> Self {
        Self { words: [0; 4] }
    }

    #[inline]
    pub const fn is_empty(&self) -> bool {
        (self.words[0] | self.words[1] | self.words[2] | self.words[3]) == 0
    }

    #[inline]
    pub fn set(&mut self, bit: u8) {
        let word = usize::from(bit >> 6);
        let shift = u32::from(bit & 63);
        self.words[word] |= 1u64 << shift;
    }

    #[inline]
    pub fn clear(&mut self, bit: u8) {
        let word = usize::from(bit >> 6);
        let shift = u32::from(bit & 63);
        self.words[word] &= !(1u64 << shift);
    }

    #[inline]
    pub const fn test(&self, bit: u8) -> bool {
        let word = (bit >> 6) as usize;
        let shift = (bit & 63) as u32;
        (self.words[word] & (1u64 << shift)) != 0
    }

    #[inline]
    pub const fn union(&self, other: &Self) -> Self {
        Self {
            words: [
                self.words[0] | other.words[0],
                self.words[1] | other.words[1],
                self.words[2] | other.words[2],
                self.words[3] | other.words[3],
            ],
        }
    }

    #[inline]
    pub const fn subtracting(&self, other: &Self) -> Self {
        Self {
            words: [
                self.words[0] & !other.words[0],
                self.words[1] & !other.words[1],
                self.words[2] & !other.words[2],
                self.words[3] & !other.words[3],
            ],
        }
    }

    #[inline]
    pub fn clear_all(&mut self) {
        self.words = [0; 4];
    }

    /// Exports all set USB HID usages in ascending order (normal keys `0x04..=0xDF`
    /// naturally precede modifiers `0xE0..=0xE7`).
    pub fn set_bits(&self) -> Vec<HidUsage> {
        if self.is_empty() {
            return Vec::new();
        }
        let mut out = Vec::new();
        for (word_idx, &word) in self.words.iter().enumerate() {
            let mut rem = word;
            let base = (word_idx as u16) * 64;
            while rem != 0 {
                let tz = rem.trailing_zeros() as u16;
                out.push(HidUsage(base + tz));
                rem &= rem.wrapping_sub(1);
            }
        }
        out
    }

    /// Extracts the 8-bit modifier bitmask (`bit i` corresponds to `0xE0 + i`).
    #[inline]
    pub const fn modifier_mask(&self) -> u8 {
        // 0xE0 = 224 = word 3, bit 32..=39
        ((self.words[3] >> 32) & 0xFF) as u8
    }
}

// ---------------------------------------------------------------------------
// UnifiedKeyMergeQueue (0.00 ms single-keyboard fast path + watermark merge)
// ---------------------------------------------------------------------------

/// A single keystroke event ordered by `SymmetricArbitrationKey`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct KeyMergeEntry {
    pub source: KeySourceId,
    pub hid_usage: HidUsage,
    pub is_down: bool,
    pub is_repeat: bool,
    pub unified_ts_us: i64,
    pub enqueue_mono_us: i64,
    pub arb_key: SymmetricArbitrationKey,
}

/// Result of enqueuing a keystroke into `UnifiedKeyMergeQueue`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum KeyMergeOutcome {
    /// 0.00 ms single-keyboard fast path: emit immediately with zero buffering delay.
    DirectFastPath(KeyMergeEntry),
    /// Co-active mode: entry was buffered and `0..=N` entries became ready to emit in strict `K(e)` order.
    Buffered(Vec<KeyMergeEntry>),
}

#[derive(Clone, Debug)]
struct MergeSourceState {
    source: KeySourceId,
    last_arrival_mono_us: i64,
    clamper: SourceMonotonicClamper,
    latest_watermark: Option<SymmetricArbitrationKey>,
}

/// N-keyboard strict total-order merge queue with 0.00 ms single-keyboard fast path.
#[derive(Clone, Debug)]
pub struct UnifiedKeyMergeQueue {
    entries: Vec<KeyMergeEntry>,
    sources: Vec<MergeSourceState>,
}

impl Default for UnifiedKeyMergeQueue {
    fn default() -> Self {
        Self::new()
    }
}

impl UnifiedKeyMergeQueue {
    pub fn new() -> Self {
        Self {
            entries: Vec::with_capacity(MAX_QUEUE_DEPTH),
            sources: Vec::with_capacity(8),
        }
    }

    /// Computes adaptive watermark hold window:
    /// `W_wm = clamp(max_rtt_us / 2 + 1_500, 2_000, 8_000)` µs.
    #[inline]
    pub fn hold_window_us(max_rtt_us: i64) -> i64 {
        let half = max_rtt_us.max(0) / 2;
        half.saturating_add(HOLD_SAFETY_MARGIN_US)
            .clamp(HOLD_WINDOW_MIN_US, HOLD_WINDOW_MAX_US)
    }

    #[inline]
    pub fn len(&self) -> usize {
        self.entries.len()
    }

    #[inline]
    pub fn is_empty(&self) -> bool {
        self.entries.is_empty()
    }

    /// Returns `true` if at least 2 distinct keyboard sources have been active within `CO_ACTIVE_WINDOW_US`.
    pub fn is_co_active(&self, now_mono_us: i64) -> bool {
        let active_count = self
            .sources
            .iter()
            .filter(|s| {
                now_mono_us >= s.last_arrival_mono_us
                    && now_mono_us.saturating_sub(s.last_arrival_mono_us) <= CO_ACTIVE_WINDOW_US
            })
            .count();
        active_count >= 2
    }

    /// Returns `true` if `source` qualifies for the 0.00 ms single-keyboard fast path at `now_mono_us`.
    pub fn is_single_source_fast_path(&self, source: &KeySourceId, now_mono_us: i64) -> bool {
        if !self.entries.is_empty() {
            return false;
        }
        !self.has_other_co_active_source(source, now_mono_us)
    }

    /// Returns the monotonic deadline (µs) for the front buffered entry, if any.
    pub fn next_deadline_mono_us(&self, max_rtt_us: i64) -> Option<i64> {
        let head = self.entries.first()?;
        Some(head.enqueue_mono_us.saturating_add(Self::hold_window_us(max_rtt_us)))
    }

    /// Enqueues a keystroke event from `source`.
    ///
    /// - If only this keyboard source has been active within `500 ms` and the queue is empty,
    ///   returns `KeyMergeOutcome::DirectFastPath` immediately (`0.00 ms` buffering).
    /// - Otherwise buffers the event in strict `SymmetricArbitrationKey` order and drains all
    ///   entries ready by watermark expiration, peer overtaking, or `MAX_QUEUE_DEPTH`.
    #[allow(clippy::too_many_arguments)]
    pub fn enqueue(
        &mut self,
        source: KeySourceId,
        hid_usage: HidUsage,
        is_down: bool,
        is_repeat: bool,
        raw_unified_ts_us: i64,
        build_key: impl FnOnce(i64) -> SymmetricArbitrationKey,
        now_mono_us: i64,
        max_rtt_us: i64,
    ) -> KeyMergeOutcome {
        let other_active = self.has_other_co_active_source(&source, now_mono_us);

        let src_state = self.get_or_insert_source(&source, now_mono_us);
        let (clamped_ts, _did_reset) = src_state.clamper.clamp(raw_unified_ts_us);
        let arb_key = build_key(clamped_ts);
        src_state.last_arrival_mono_us = now_mono_us;
        src_state.latest_watermark = Some(arb_key);

        let entry = KeyMergeEntry {
            source,
            hid_usage,
            is_down,
            is_repeat,
            unified_ts_us: clamped_ts,
            enqueue_mono_us: now_mono_us,
            arb_key,
        };

        if !other_active && self.entries.is_empty() {
            return KeyMergeOutcome::DirectFastPath(entry);
        }

        self.insert_sorted(entry);
        let ready = self.drain_ready(now_mono_us, max_rtt_us);
        KeyMergeOutcome::Buffered(ready)
    }

    /// Drains all front entries whose watermark hold expired, were overtaken by all other
    /// co-active keyboard sources, or exceed `MAX_QUEUE_DEPTH`.
    pub fn drain_ready(&mut self, now_mono_us: i64, max_rtt_us: i64) -> Vec<KeyMergeEntry> {
        if self.entries.is_empty() {
            return Vec::new();
        }
        let hold_us = Self::hold_window_us(max_rtt_us);
        let mut ready = Vec::new();

        while let Some(head) = self.entries.first() {
            let hold_expired = now_mono_us.saturating_sub(head.enqueue_mono_us) >= hold_us;
            let depth_exceeded = self.entries.len() > MAX_QUEUE_DEPTH;
            let overtaken = self.is_overtaken_by_all_other_co_active(head, now_mono_us);

            if hold_expired || depth_exceeded || overtaken {
                ready.push(self.entries.remove(0));
            } else {
                break;
            }
        }
        ready
    }

    /// Unconditionally drains all buffered entries in strict `SymmetricArbitrationKey` order.
    pub fn flush_all(&mut self) -> Vec<KeyMergeEntry> {
        let mut out = Vec::with_capacity(self.entries.len());
        out.append(&mut self.entries);
        out
    }

    /// Removes per-source tracking state for a disconnected host.
    pub fn remove_host(&mut self, host_id: &HostId) {
        self.sources.retain(|s| s.source.host_id != *host_id);
    }

    /// Resets queue and all per-source watermarks.
    pub fn reset(&mut self) {
        self.entries.clear();
        self.sources.clear();
    }

    fn has_other_co_active_source(&self, source: &KeySourceId, now_mono_us: i64) -> bool {
        self.sources.iter().any(|s| {
            s.source != *source
                && now_mono_us >= s.last_arrival_mono_us
                && now_mono_us.saturating_sub(s.last_arrival_mono_us) <= CO_ACTIVE_WINDOW_US
        })
    }

    fn is_overtaken_by_all_other_co_active(&self, head: &KeyMergeEntry, now_mono_us: i64) -> bool {
        let mut saw_other = false;
        for s in &self.sources {
            if s.source == head.source {
                continue;
            }
            if now_mono_us < s.last_arrival_mono_us
                || now_mono_us.saturating_sub(s.last_arrival_mono_us) > CO_ACTIVE_WINDOW_US
            {
                continue;
            }
            saw_other = true;
            match s.latest_watermark {
                Some(wm) if head.arb_key < wm => {}
                _ => return false,
            }
        }
        saw_other
    }

    fn get_or_insert_source(
        &mut self,
        source: &KeySourceId,
        now_mono_us: i64,
    ) -> &mut MergeSourceState {
        if let Some(pos) = self.sources.iter().position(|s| s.source == *source) {
            return &mut self.sources[pos];
        }
        self.sources.push(MergeSourceState {
            source: source.clone(),
            last_arrival_mono_us: now_mono_us,
            clamper: SourceMonotonicClamper::new(),
            latest_watermark: None,
        });
        let last = self.sources.len() - 1;
        &mut self.sources[last]
    }

    fn insert_sorted(&mut self, entry: KeyMergeEntry) {
        let pos = self
            .entries
            .partition_point(|existing| existing.arb_key <= entry.arb_key);
        self.entries.insert(pos, entry);
    }
}

// ---------------------------------------------------------------------------
// PerSourceKeyTracker (per-(HostId, ActorId) 256-bit HID + modifier ref-count + 1500 ms watchdog)
// ---------------------------------------------------------------------------

/// Edge transition emitted by [`PerSourceKeyTracker::on_key`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct KeyTransition {
    /// Whether an OS key event should be injected (suppresses duplicate modifier press or
    /// premature modifier release while another source still holds it).
    pub should_emit_os_event: bool,
    /// Key press (`true`) or release (`false`) direction when `should_emit_os_event` is `true`.
    pub emit_is_down: bool,
    /// Current aggregate modifier bitmask (`bit i` = `0xE0 + i`) across all active sources.
    pub union_modifiers_mask: u8,
}

#[derive(Clone, Debug)]
struct TrackedSourceKeys {
    source: KeySourceId,
    held: HidBitSet256,
}

#[derive(Clone, Debug)]
struct HostWatchdogEntry {
    host_id: HostId,
    last_heartbeat_mono_us: i64,
    swept_for_timeout: bool,
}

/// Tracks per-`(HostId, ActorId)` 256-bit USB HID held-key bitmaps, aggregate OS-injected state,
/// reference-counted modifier OR union (`0xE0..=0xE7`), and the 1,500 ms anti-stuck-key watchdog.
#[derive(Clone, Debug, Default)]
pub struct PerSourceKeyTracker {
    sources: Vec<TrackedSourceKeys>,
    injected_os_state: HidBitSet256,
    modifier_ref_counts: [u16; 8],
    watchdogs: Vec<HostWatchdogEntry>,
}

impl PerSourceKeyTracker {
    pub fn new() -> Self {
        Self {
            sources: Vec::with_capacity(8),
            injected_os_state: HidBitSet256::new(),
            modifier_ref_counts: [0; 8],
            watchdogs: Vec::with_capacity(8),
        }
    }

    /// Records a key press/release for `source` and returns the OS edge injection decision.
    pub fn on_key(
        &mut self,
        source: &KeySourceId,
        hid_usage: HidUsage,
        is_down: bool,
        now_mono_us: i64,
    ) -> KeyTransition {
        self.record_heartbeat(&source.host_id, now_mono_us);

        if hid_usage.0 > 0xFF {
            return KeyTransition {
                should_emit_os_event: true,
                emit_is_down: is_down,
                union_modifiers_mask: self.union_modifiers_mask(),
            };
        }

        let bit = hid_usage.0 as u8;
        let is_mod = is_hid_modifier(hid_usage);
        let mod_idx = if is_mod {
            Some((hid_usage.0 - HID_MOD_LEFT_CTRL) as usize)
        } else {
            None
        };

        let src_idx = self.get_or_insert_source_idx(source);
        let was_held_by_src = self.sources[src_idx].held.test(bit);
        let mut should_emit = false;

        if is_down {
            if !was_held_by_src {
                self.sources[src_idx].held.set(bit);
                if let Some(mi) = mod_idx {
                    self.modifier_ref_counts[mi] = self.modifier_ref_counts[mi].saturating_add(1);
                }
            }
            if is_mod {
                if !self.injected_os_state.test(bit) {
                    self.injected_os_state.set(bit);
                    should_emit = true;
                }
            } else {
                // Normal keys allow overlapping press events; paired KeyUp fires only when last source releases.
                self.injected_os_state.set(bit);
                should_emit = true;
            }
        } else {
            if was_held_by_src {
                self.sources[src_idx].held.clear(bit);
                if let Some(mi) = mod_idx {
                    self.modifier_ref_counts[mi] = self.modifier_ref_counts[mi].saturating_sub(1);
                }
            }
            let still_held_anywhere = if let Some(mi) = mod_idx {
                self.modifier_ref_counts[mi] > 0
            } else {
                self.is_held_by_any_source(bit)
            };
            if !still_held_anywhere && self.injected_os_state.test(bit) {
                self.injected_os_state.clear(bit);
                should_emit = true;
            }
        }

        KeyTransition {
            should_emit_os_event: should_emit,
            emit_is_down: is_down,
            union_modifiers_mask: self.union_modifiers_mask(),
        }
    }

    /// Returns `true` if `source` currently holds `hid_usage`.
    pub fn is_held_by(&self, source: &KeySourceId, hid_usage: HidUsage) -> bool {
        if hid_usage.0 > 0xFF {
            return false;
        }
        let bit = hid_usage.0 as u8;
        self.sources
            .iter()
            .find(|s| s.source == *source)
            .is_some_and(|s| s.held.test(bit))
    }

    /// Returns `true` if `hid_usage` is currently injected as pressed in the target OS.
    #[inline]
    pub const fn is_injected_in_os(&self, hid_usage: HidUsage) -> bool {
        if hid_usage.0 > 0xFF {
            return false;
        }
        self.injected_os_state.test(hid_usage.0 as u8)
    }

    /// Returns the current reference count for modifier `usage` (`0xE0..=0xE7`), or `0` for non-modifiers.
    #[inline]
    pub const fn modifier_ref_count(&self, usage: HidUsage) -> u16 {
        if is_hid_modifier(usage) {
            self.modifier_ref_counts[(usage.0 - HID_MOD_LEFT_CTRL) as usize]
        } else {
            0
        }
    }

    /// Returns the aggregate OR-union bitmask of held modifiers (`bit i` = `0xE0 + i`).
    #[inline]
    pub fn union_modifiers_mask(&self) -> u8 {
        let mut mask = 0u8;
        for (i, &rc) in self.modifier_ref_counts.iter().enumerate() {
            if rc > 0 {
                mask |= 1u8 << i;
            }
        }
        mask
    }

    /// Returns `true` if any source or aggregate OS state currently has a key held down.
    pub fn has_any_held_keys(&self) -> bool {
        !self.injected_os_state.is_empty() || self.sources.iter().any(|s| !s.held.is_empty())
    }

    /// Sweeps ONLY keys held by `(host_id, actor_id)` that are NOT held by any other source.
    ///
    /// Critical for Phase 5: sweeping an AI Agent's keys releases everything the Agent held
    /// while 100% preserving any modifier (e.g. `Shift`) currently held by the human!
    pub fn sweep_source(&mut self, host_id: &HostId, actor_id: &ActorId) -> Vec<InjectEvent> {
        let target = KeySourceId {
            host_id: host_id.clone(),
            actor_id: *actor_id,
        };
        let Some(pos) = self.sources.iter().position(|s| s.source == target) else {
            return Vec::new();
        };

        let target_bits = self.sources[pos].held;
        if target_bits.is_empty() {
            return Vec::new();
        }

        // Decrement modifier ref-counts for modifiers held by this source.
        for i in 0..8usize {
            let bit = (HID_MOD_LEFT_CTRL as u8) + (i as u8);
            if target_bits.test(bit) {
                self.modifier_ref_counts[i] = self.modifier_ref_counts[i].saturating_sub(1);
            }
        }
        self.sources[pos].held.clear_all();

        // Compute union of all remaining sources.
        let mut others = HidBitSet256::new();
        for (idx, s) in self.sources.iter().enumerate() {
            if idx != pos {
                others = others.union(&s.held);
            }
        }

        let exclusive = target_bits.subtracting(&others);
        self.injected_os_state = self.injected_os_state.subtracting(&exclusive);

        exclusive
            .set_bits()
            .into_iter()
            .map(|usage| make_key_up_inject(usage, *actor_id))
            .collect()
    }

    /// Sweeps all sources belonging to `host_id`, releasing only keys not still held by another host.
    pub fn sweep_host(&mut self, host_id: &HostId) -> Vec<InjectEvent> {
        let matching_actors: Vec<ActorId> = self
            .sources
            .iter()
            .filter(|s| s.source.host_id == *host_id && !s.held.is_empty())
            .map(|s| s.source.actor_id)
            .collect();

        let mut events = Vec::new();
        for actor_id in matching_actors {
            events.extend(self.sweep_source(host_id, &actor_id));
        }
        events
    }

    /// Sweeps ALL held keys across every `(HostId, ActorId)` entry where
    /// `actor_id.kind == ActorKind::AiAgent`, releasing only keys not still held by any
    /// human source (100% preserving human keys and modifiers).
    pub fn sweep_all_ai_agents(&mut self) -> Vec<InjectEvent> {
        let agent_sources: Vec<(HostId, ActorId)> = self
            .sources
            .iter()
            .filter(|s| s.source.actor_id.kind == ActorKind::AiAgent && !s.held.is_empty())
            .map(|s| (s.source.host_id.clone(), s.source.actor_id))
            .collect();

        let mut events = Vec::new();
        for (host_id, actor_id) in agent_sources {
            events.extend(self.sweep_source(&host_id, &actor_id));
        }
        events
    }

    /// Releases every currently held key across all sources and resets all bitmaps and ref-counts.
    pub fn sweep_all(&mut self) -> Vec<InjectEvent> {
        let mut combined = self.injected_os_state;
        for s in &mut self.sources {
            combined = combined.union(&s.held);
            s.held.clear_all();
        }
        self.injected_os_state.clear_all();
        self.modifier_ref_counts = [0; 8];

        combined
            .set_bits()
            .into_iter()
            .map(|usage| make_key_up_inject(usage, ActorId::HUMAN))
            .collect()
    }

    /// Records a keepalive heartbeat or input arrival from `host_id` at `now_mono_us`.
    pub fn record_heartbeat(&mut self, host_id: &HostId, now_mono_us: i64) {
        if let Some(w) = self.watchdogs.iter_mut().find(|w| w.host_id == *host_id) {
            w.last_heartbeat_mono_us = now_mono_us;
            w.swept_for_timeout = false;
        } else {
            self.watchdogs.push(HostWatchdogEntry {
                host_id: host_id.clone(),
                last_heartbeat_mono_us: now_mono_us,
                swept_for_timeout: false,
            });
        }
    }

    /// Removes watchdog state for a peer (after sweeping its keys).
    pub fn remove_host(&mut self, host_id: &HostId) -> Vec<InjectEvent> {
        let swept = self.sweep_host(host_id);
        self.sources.retain(|s| s.source.host_id != *host_id);
        self.watchdogs.retain(|w| w.host_id != *host_id);
        swept
    }

    /// Evaluates the 1,500 ms anti-stuck-key watchdog for all remote hosts (`host_id != local_host_id`).
    /// Returns every newly timed-out remote host along with its swept key-up events (which may be
    /// empty if the peer only held mouse buttons).
    pub fn poll_watchdog_timeouts(
        &mut self,
        now_mono_us: i64,
        local_host_id: &HostId,
    ) -> Vec<(HostId, Vec<InjectEvent>)> {
        let mut timed_out_hosts = Vec::new();
        for w in &mut self.watchdogs {
            if w.host_id == *local_host_id || w.swept_for_timeout {
                continue;
            }
            if now_mono_us >= w.last_heartbeat_mono_us
                && now_mono_us.saturating_sub(w.last_heartbeat_mono_us) >= KVM_WATCHDOG_TIMEOUT_US
            {
                w.swept_for_timeout = true;
                timed_out_hosts.push(w.host_id.clone());
            }
        }

        let mut results = Vec::with_capacity(timed_out_hosts.len());
        for host_id in timed_out_hosts {
            let events = self.sweep_host(&host_id);
            results.push((host_id, events));
        }
        results
    }

    /// Evaluates the 1,500 ms anti-stuck-key watchdog for all remote hosts (`host_id != local_host_id`).
    /// For every remote host with `now_mono_us - last_seen >= KVM_WATCHDOG_TIMEOUT_US`, sweeps its
    /// held keys and returns `(host_id, key_up_events)` so zero keys ever remain stuck.
    pub fn poll_watchdog_sweeps(
        &mut self,
        now_mono_us: i64,
        local_host_id: &HostId,
    ) -> Vec<(HostId, Vec<InjectEvent>)> {
        self.poll_watchdog_timeouts(now_mono_us, local_host_id)
            .into_iter()
            .filter(|(_, events)| !events.is_empty())
            .collect()
    }

    fn get_or_insert_source_idx(&mut self, source: &KeySourceId) -> usize {
        if let Some(pos) = self.sources.iter().position(|s| s.source == *source) {
            return pos;
        }
        self.sources.push(TrackedSourceKeys {
            source: source.clone(),
            held: HidBitSet256::new(),
        });
        self.sources.len() - 1
    }

    fn is_held_by_any_source(&self, bit: u8) -> bool {
        self.sources.iter().any(|s| s.held.test(bit))
    }
}

#[inline]
fn make_key_up_inject(usage: HidUsage, actor_id: ActorId) -> InjectEvent {
    InjectEvent {
        kind: INJECT_KIND_KEY_HID,
        actor_kind: actor_id.kind,
        hid_usage: usage,
        param1: 0, // 0 = KeyUp, 1 = KeyDown
        param2: 0,
        param3: 0,
        flags: MD_SELF_INJECTED_MAGIC,
        actor_id_short: actor_id.short_id,
    }
}
