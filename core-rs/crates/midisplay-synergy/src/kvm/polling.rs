//! M5 Adaptive 3-Tier Polling Rate Controller & Relative Mouse / Wheel Coalescers
//! (RUST_CORE_SPEC §6.3.3).

use crate::normalize_polling_rate_hz;

/// RTT threshold below which wired links with 0% loss qualify for `Direct1000Hz` (2 ms).
pub const DIRECT_1000HZ_RTT_THRESHOLD_US: i64 = 2_000;

/// RTT threshold below which clean Wi-Fi links qualify for `Wifi500Hz` (15 ms).
pub const WIFI_500HZ_RTT_THRESHOLD_US: i64 = 15_000;

/// RTT threshold triggering immediate polling-rate downgrade (40 ms).
pub const DOWNGRADE_RTT_THRESHOLD_US: i64 = 40_000;

/// Continuous stable low-RTT duration required before upgrading back toward `1000 Hz` (3 s).
pub const UPGRADE_STABLE_WINDOW_US: i64 = 3_000_000;

/// Smooth wheel coalescing window (16 ms ≈ 60 Hz).
pub const WHEEL_COALESCE_WINDOW_US: i64 = 16_000;

/// Standard wire wheel units per discrete physical notch (`+120` up / `-120` down).
pub const WHEEL_UNITS_PER_NOTCH: i32 = 120;

/// Maximum discrete wheel detents emitted per coalesced frame (`<= 3` notches = `±360` units).
pub const WHEEL_MAX_DISCRETE_NOTCHES: i32 = 3;

/// Maximum discrete wheel delta in wire units per frame (`3 * 120 = 360`).
pub const WHEEL_MAX_DISCRETE_UNITS: i32 = WHEEL_UNITS_PER_NOTCH * WHEEL_MAX_DISCRETE_NOTCHES;

/// Adaptive 3-tier KVM polling rate tiers.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub enum PollingTier {
    /// Wi-Fi congested / fallback tier (`250 Hz`, `4_000 µs` coalescing window).
    Wifi250Hz = 0,
    /// Clean Wi-Fi tier (`500 Hz`, `2_000 µs` coalescing window).
    Wifi500Hz = 1,
    /// Wired direct tier (`1000 Hz`, `0 µs` zero-delay passthrough; RTT < 2 ms, 0% loss).
    #[default]
    Direct1000Hz = 2,
}

impl PollingTier {
    /// Returns the tier's polling rate in Hz (`250`, `500`, or `1000`).
    #[inline]
    pub const fn hz(self) -> u16 {
        match self {
            Self::Wifi250Hz => 250,
            Self::Wifi500Hz => 500,
            Self::Direct1000Hz => 1000,
        }
    }

    /// Returns the relative mouse motion coalescing window in microseconds (`0`, `2_000`, or `4_000`).
    #[inline]
    pub const fn coalesce_window_us(self) -> i64 {
        match self {
            Self::Direct1000Hz => 0,
            Self::Wifi500Hz => 2_000,
            Self::Wifi250Hz => 4_000,
        }
    }

    /// Maps an arbitrary requested Hz value to one of the three supported tiers.
    #[inline]
    pub fn from_hz(hz: u16) -> Self {
        match normalize_polling_rate_hz(hz) {
            250 => Self::Wifi250Hz,
            500 => Self::Wifi500Hz,
            _ => Self::Direct1000Hz,
        }
    }
}

/// Adaptive 3-tier polling-rate controller with immediate downgrade on congestion/loss
/// and 3-second stability hysteresis before upgrading back toward `1000 Hz`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct AdaptivePollingController {
    current_tier: PollingTier,
    manual_override: Option<PollingTier>,
    upgrade_candidate: Option<PollingTier>,
    stable_since_mono_us: Option<i64>,
    last_rtt_us: i64,
    last_wired: bool,
    last_loss_permille: u16,
}

impl Default for AdaptivePollingController {
    fn default() -> Self {
        Self::new()
    }
}

impl AdaptivePollingController {
    pub fn new() -> Self {
        Self {
            current_tier: PollingTier::Direct1000Hz,
            manual_override: None,
            upgrade_candidate: None,
            stable_since_mono_us: None,
            last_rtt_us: 0,
            last_wired: true,
            last_loss_permille: 0,
        }
    }

    /// Returns the effective active polling tier (honoring manual override if set).
    #[inline]
    pub const fn active_tier(&self) -> PollingTier {
        match self.manual_override {
            Some(tier) => tier,
            None => self.current_tier,
        }
    }

    /// Returns the effective active polling rate in Hz.
    #[inline]
    pub const fn active_hz(&self) -> u16 {
        self.active_tier().hz()
    }

    /// Explicitly locks the polling rate to the normalized tier of `hz` (pass `None` to restore auto).
    pub fn set_manual_override_hz(&mut self, hz: Option<u16>) {
        self.manual_override = hz.map(PollingTier::from_hz);
        if let Some(tier) = self.manual_override {
            self.current_tier = tier;
        }
    }

    /// Feeds a link telemetry sample (`rtt_us`, `wired`, `loss_permille` in 0..=1000) at `now_mono_us`
    /// and returns the resulting active [`PollingTier`].
    pub fn on_link_sample(
        &mut self,
        rtt_us: i64,
        wired: bool,
        loss_permille: u16,
        now_mono_us: i64,
    ) -> PollingTier {
        let clamped_rtt = rtt_us.max(0);
        self.last_rtt_us = clamped_rtt;
        self.last_wired = wired;
        self.last_loss_permille = loss_permille;

        if let Some(forced) = self.manual_override {
            return forced;
        }

        // Immediate downgrade on RTT >= 40 ms or any packet loss.
        if clamped_rtt >= DOWNGRADE_RTT_THRESHOLD_US || loss_permille > 0 {
            self.upgrade_candidate = None;
            self.stable_since_mono_us = None;
            self.current_tier = if clamped_rtt >= DOWNGRADE_RTT_THRESHOLD_US || loss_permille >= 10
            {
                PollingTier::Wifi250Hz
            } else {
                match self.current_tier {
                    PollingTier::Direct1000Hz => PollingTier::Wifi500Hz,
                    PollingTier::Wifi500Hz | PollingTier::Wifi250Hz => PollingTier::Wifi250Hz,
                }
            };
            return self.current_tier;
        }

        // Determine highest tier currently supported by link conditions.
        let target = if wired && clamped_rtt < DIRECT_1000HZ_RTT_THRESHOLD_US && loss_permille == 0
        {
            PollingTier::Direct1000Hz
        } else if clamped_rtt < WIFI_500HZ_RTT_THRESHOLD_US && loss_permille == 0 {
            PollingTier::Wifi500Hz
        } else {
            PollingTier::Wifi250Hz
        };

        if target < self.current_tier {
            // Immediate downgrade when link no longer satisfies current tier (e.g. wired -> Wi-Fi).
            self.current_tier = target;
            self.upgrade_candidate = None;
            self.stable_since_mono_us = None;
        } else if target > self.current_tier {
            // Require continuous 3_000_000 µs (3 s) of qualifying samples before upgrading.
            match (self.upgrade_candidate, self.stable_since_mono_us) {
                (Some(prev_cand), Some(since)) if prev_cand <= target => {
                    if now_mono_us >= since
                        && now_mono_us.saturating_sub(since) >= UPGRADE_STABLE_WINDOW_US
                    {
                        self.current_tier = target;
                        self.upgrade_candidate = None;
                        self.stable_since_mono_us = None;
                    }
                }
                _ => {
                    self.upgrade_candidate = Some(target);
                    self.stable_since_mono_us = Some(now_mono_us);
                }
            }
        } else {
            self.upgrade_candidate = None;
            self.stable_since_mono_us = None;
        }

        self.current_tier
    }

    /// Re-evaluates stability progression at `now_mono_us` using the most recent link sample.
    pub fn tick(&mut self, now_mono_us: i64) -> PollingTier {
        self.on_link_sample(
            self.last_rtt_us,
            self.last_wired,
            self.last_loss_permille,
            now_mono_us,
        )
    }
}

/// Relative mouse motion coalescer adhering to [`PollingTier::coalesce_window_us`].
/// Emits with `0 µs` delay at `Direct1000Hz`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct MouseMotionCoalescer {
    pending_dx: i32,
    pending_dy: i32,
    window_start_mono_us: Option<i64>,
}

impl MouseMotionCoalescer {
    pub const fn new() -> Self {
        Self {
            pending_dx: 0,
            pending_dy: 0,
            window_start_mono_us: None,
        }
    }

    /// Pushes relative motion `(dx, dy)` at `now_mono_us`.
    /// Returns `Some((emitted_dx, emitted_dy))` immediately at `Direct1000Hz` or once the
    /// tier's coalescing window has elapsed.
    pub fn push(
        &mut self,
        dx: i32,
        dy: i32,
        now_mono_us: i64,
        tier: PollingTier,
    ) -> Option<(i32, i32)> {
        if dx == 0 && dy == 0 {
            return self.flush_if_ready(now_mono_us, tier);
        }
        let window_us = tier.coalesce_window_us();
        if window_us == 0 {
            let out_dx = self.pending_dx.saturating_add(dx);
            let out_dy = self.pending_dy.saturating_add(dy);
            self.reset();
            return Some((out_dx, out_dy));
        }

        self.pending_dx = self.pending_dx.saturating_add(dx);
        self.pending_dy = self.pending_dy.saturating_add(dy);
        let start = *self.window_start_mono_us.get_or_insert(now_mono_us);

        if now_mono_us >= start && now_mono_us.saturating_sub(start) >= window_us {
            let out = (self.pending_dx, self.pending_dy);
            self.reset();
            Some(out)
        } else {
            None
        }
    }

    /// Flushes accumulated relative motion if the tier window has elapsed.
    pub fn flush_if_ready(&mut self, now_mono_us: i64, tier: PollingTier) -> Option<(i32, i32)> {
        let start = self.window_start_mono_us?;
        if self.pending_dx == 0 && self.pending_dy == 0 {
            self.reset();
            return None;
        }
        if tier.coalesce_window_us() == 0
            || (now_mono_us >= start
                && now_mono_us.saturating_sub(start) >= tier.coalesce_window_us())
        {
            let out = (self.pending_dx, self.pending_dy);
            self.reset();
            Some(out)
        } else {
            None
        }
    }

    /// Immediately flushes any pending relative motion (e.g., before sending a mouse button click).
    pub fn flush_now(&mut self) -> Option<(i32, i32)> {
        if self.pending_dx == 0 && self.pending_dy == 0 {
            self.reset();
            return None;
        }
        let out = (self.pending_dx, self.pending_dy);
        self.reset();
        Some(out)
    }

    #[inline]
    pub const fn has_pending(&self) -> bool {
        self.pending_dx != 0 || self.pending_dy != 0
    }

    #[inline]
    pub fn reset(&mut self) {
        self.pending_dx = 0;
        self.pending_dy = 0;
        self.window_start_mono_us = None;
    }
}

/// Emitted coalesced scroll wheel frame.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CoalescedWheel {
    pub dx: i32,
    pub dy: i32,
    pub is_continuous: bool,
}

/// Smooth wheel coalescer (`16_000 µs` window, discrete detents capped at `<= 3` per frame).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct WheelCoalescer {
    pending_dx: i32,
    pending_dy: i32,
    is_continuous: bool,
    window_start_mono_us: Option<i64>,
}

impl WheelCoalescer {
    pub const fn new() -> Self {
        Self {
            pending_dx: 0,
            pending_dy: 0,
            is_continuous: false,
            window_start_mono_us: None,
        }
    }

    /// Pushes a wheel delta at `now_mono_us`. Emits a coalesced frame once `16_000 µs` elapses.
    pub fn push(
        &mut self,
        dx: i32,
        dy: i32,
        is_continuous: bool,
        now_mono_us: i64,
    ) -> Option<CoalescedWheel> {
        if dx == 0 && dy == 0 {
            return self.flush_if_ready(now_mono_us);
        }

        // If switching between discrete and continuous mid-window, flush previous mode first.
        let mut flushed_prev = None;
        if self.window_start_mono_us.is_some() && self.is_continuous != is_continuous {
            flushed_prev = self.flush_now();
        }

        self.is_continuous = is_continuous;
        self.pending_dx = self.pending_dx.saturating_add(dx);
        self.pending_dy = self.pending_dy.saturating_add(dy);
        let start = *self.window_start_mono_us.get_or_insert(now_mono_us);

        if flushed_prev.is_some() {
            return flushed_prev;
        }

        if now_mono_us >= start && now_mono_us.saturating_sub(start) >= WHEEL_COALESCE_WINDOW_US {
            self.flush_now()
        } else {
            None
        }
    }

    /// Flushes accumulated wheel deltas if the `16_000 µs` window has elapsed.
    pub fn flush_if_ready(&mut self, now_mono_us: i64) -> Option<CoalescedWheel> {
        let start = self.window_start_mono_us?;
        if now_mono_us >= start && now_mono_us.saturating_sub(start) >= WHEEL_COALESCE_WINDOW_US {
            self.flush_now()
        } else {
            None
        }
    }

    /// Immediately emits any accumulated wheel delta, capping discrete scrolls to `<= 3` detents.
    pub fn flush_now(&mut self) -> Option<CoalescedWheel> {
        if self.pending_dx == 0 && self.pending_dy == 0 {
            self.reset();
            return None;
        }
        let (dx, dy) = if self.is_continuous {
            (self.pending_dx, self.pending_dy)
        } else {
            (
                self.pending_dx
                    .clamp(-WHEEL_MAX_DISCRETE_UNITS, WHEEL_MAX_DISCRETE_UNITS),
                self.pending_dy
                    .clamp(-WHEEL_MAX_DISCRETE_UNITS, WHEEL_MAX_DISCRETE_UNITS),
            )
        };
        let is_continuous = self.is_continuous;
        self.reset();
        Some(CoalescedWheel {
            dx,
            dy,
            is_continuous,
        })
    }

    #[inline]
    pub const fn has_pending(&self) -> bool {
        self.pending_dx != 0 || self.pending_dy != 0
    }

    #[inline]
    pub fn reset(&mut self) {
        self.pending_dx = 0;
        self.pending_dy = 0;
        self.is_continuous = false;
        self.window_start_mono_us = None;
    }
}
