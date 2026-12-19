//! Cross-platform monotonic microsecond clock sources (`os_clock`).
//!
//! Uses native hardware monotonic clocks where available (macOS `mach_continuous_time`,
//! Windows `QueryPerformanceCounter`, Unix `Instant` fallback) with zero external
//! crate dependencies and audited `unsafe` blocks.

#![allow(unsafe_code)]

use core::ffi::c_void;
use midisplay_clock::{ClockSourceId, HwEventTimestamp, MonotonicClockSource};
use std::sync::atomic::{AtomicI64, Ordering};

/// Platform native monotonic clock source.
pub struct OsMonotonicClock {
    last_us: AtomicI64,
    #[cfg(target_os = "macos")]
    numer: u32,
    #[cfg(target_os = "macos")]
    denom: u32,
    #[cfg(windows)]
    qpc_freq: i64,
    #[cfg(all(unix, not(target_os = "macos")))]
    origin: std::time::Instant,
}

/// cbindgen:ignore
#[cfg(target_os = "macos")]
#[repr(C)]
struct MachTimebaseInfo {
    numer: u32,
    denom: u32,
}

#[cfg(target_os = "macos")]
extern "C" {
    fn mach_continuous_time() -> u64;
    fn mach_timebase_info(info: *mut MachTimebaseInfo) -> i32;
}

#[cfg(windows)]
extern "system" {
    fn QueryPerformanceCounter(lp_performance_count: *mut i64) -> i32;
    fn QueryPerformanceFrequency(lp_frequency: *mut i64) -> i32;
}

impl OsMonotonicClock {
    pub fn new() -> Self {
        #[cfg(target_os = "macos")]
        {
            let mut info = MachTimebaseInfo { numer: 1, denom: 1 };
            // SAFETY: `info` is a valid stack-allocated `MachTimebaseInfo` struct;
            // `mach_timebase_info` writes its numerator/denominator fields synchronously.
            let rc = unsafe { mach_timebase_info(&mut info) };
            let (numer, denom) = if rc == 0 && info.denom > 0 {
                (info.numer, info.denom)
            } else {
                (1, 1)
            };
            Self {
                last_us: AtomicI64::new(0),
                numer,
                denom,
            }
        }

        #[cfg(windows)]
        {
            let mut freq: i64 = 1_000_000;
            // SAFETY: `freq` is a valid stack-allocated `i64`; `QueryPerformanceFrequency`
            // writes the system QPC tick frequency synchronously.
            let ok = unsafe { QueryPerformanceFrequency(&mut freq) };
            let qpc_freq = if ok != 0 && freq > 0 { freq } else { 1_000_000 };
            Self {
                last_us: AtomicI64::new(0),
                qpc_freq,
            }
        }

        #[cfg(all(unix, not(target_os = "macos")))]
        {
            Self {
                last_us: AtomicI64::new(0),
                origin: std::time::Instant::now(),
            }
        }
    }

    fn raw_now_us(&self) -> i64 {
        #[cfg(target_os = "macos")]
        {
            // SAFETY: `mach_continuous_time` takes no arguments and is thread-safe.
            let ticks = unsafe { mach_continuous_time() };
            let us = (u128::from(ticks) * u128::from(self.numer))
                / (u128::from(self.denom) * 1_000u128);
            us.min(i64::MAX as u128) as i64
        }

        #[cfg(windows)]
        {
            let mut ticks: i64 = 0;
            // SAFETY: `ticks` is a valid stack-allocated `i64`; `QueryPerformanceCounter`
            // writes the current counter synchronously.
            let _ = unsafe { QueryPerformanceCounter(&mut ticks) };
            let f = self.qpc_freq;
            let secs = ticks / f;
            let rem = ticks % f;
            secs.saturating_mul(1_000_000)
                .saturating_add((rem.saturating_mul(1_000_000)) / f)
        }

        #[cfg(all(unix, not(target_os = "macos")))]
        {
            let elapsed = self.origin.elapsed().as_micros();
            elapsed.min(i64::MAX as u128) as i64
        }
    }
}

impl Default for OsMonotonicClock {
    fn default() -> Self {
        Self::new()
    }
}

impl MonotonicClockSource for OsMonotonicClock {
    fn now_us(&self) -> i64 {
        let sample = self.raw_now_us();
        // Enforce strict non-decreasing monotonicity.
        let prev = self.last_us.fetch_max(sample, Ordering::AcqRel);
        sample.max(prev)
    }

    fn source_id(&self) -> ClockSourceId {
        #[cfg(target_os = "macos")]
        {
            ClockSourceId::MachContinuous
        }
        #[cfg(windows)]
        {
            ClockSourceId::Qpc
        }
        #[cfg(all(unix, not(target_os = "macos")))]
        {
            ClockSourceId::MonotonicRaw
        }
    }

    fn resolution_ns(&self) -> u32 {
        #[cfg(target_os = "macos")]
        {
            u64::from(self.numer)
                .div_ceil(u64::from(self.denom))
                .max(1) as u32
        }
        #[cfg(windows)]
        {
            (1_000_000_000i64 / self.qpc_freq).max(1) as u32
        }
        #[cfg(all(unix, not(target_os = "macos")))]
        {
            1_000
        }
    }

    fn counts_suspend(&self) -> bool {
        cfg!(any(target_os = "macos", windows))
    }

    fn hw_event_to_mono_us(&self, hw: HwEventTimestamp, now_us: i64) -> i64 {
        const MAX_BACKDATE_US: i64 = 50_000;
        match hw {
            HwEventTimestamp::MachAbsoluteNs { ev_ns, abs_now_ns } => {
                let back_us = (abs_now_ns.saturating_sub(ev_ns) / 1_000) as i64;
                now_us.saturating_sub(back_us.clamp(0, MAX_BACKDATE_US))
            }
            HwEventTimestamp::QpcTicks { ticks, freq_hz } => {
                if freq_hz <= 0 {
                    return now_us;
                }
                let secs = ticks / freq_hz;
                let rem = ticks % freq_hz;
                secs.saturating_mul(1_000_000)
                    .saturating_add((rem.saturating_mul(1_000_000)) / freq_hz)
            }
            HwEventTimestamp::HookTickMs32 { hook_ms, now_ms } => {
                let lag_ms = i64::from(now_ms.wrapping_sub(hook_ms).min(50));
                now_us.saturating_sub(lag_ms * 1_000)
            }
            HwEventTimestamp::MonotonicNs {
                ev_ns,
                mono_now_ns,
            } => {
                let back_us = (mono_now_ns.saturating_sub(ev_ns) / 1_000) as i64;
                now_us.saturating_sub(back_us.clamp(0, MAX_BACKDATE_US))
            }
        }
    }
}

/// Host-injected deterministic clock override wrapper (test harnesses only).
pub struct HostOverrideClock {
    callback: extern "C" fn(*mut c_void) -> i64,
    user_data: usize,
    last_us: AtomicI64,
}

impl HostOverrideClock {
    pub fn new(callback: extern "C" fn(*mut c_void) -> i64, user_data: *mut c_void) -> Self {
        Self {
            callback,
            user_data: user_data as usize,
            last_us: AtomicI64::new(i64::MIN),
        }
    }
}

impl MonotonicClockSource for HostOverrideClock {
    fn now_us(&self) -> i64 {
        let sample = (self.callback)(self.user_data as *mut c_void);
        let prev = self.last_us.fetch_max(sample, Ordering::AcqRel);
        sample.max(prev)
    }

    fn source_id(&self) -> ClockSourceId {
        ClockSourceId::Virtual
    }

    fn resolution_ns(&self) -> u32 {
        1_000
    }

    fn counts_suspend(&self) -> bool {
        true
    }

    fn hw_event_to_mono_us(&self, _hw: HwEventTimestamp, now_us: i64) -> i64 {
        now_us
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn os_monotonic_clock_is_non_decreasing() {
        let clk = OsMonotonicClock::new();
        let t1 = clk.now_us();
        let t2 = clk.now_us();
        assert!(t2 >= t1);
        assert!(clk.resolution_ns() >= 1);
    }
}
