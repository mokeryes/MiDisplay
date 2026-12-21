//! Safe RAII wrapper for statically bundled `third_party/webrtc_aec3` (RUST_CORE_SPEC §5.7.2).
//!
//! When the `bundled-aec3` Cargo feature is enabled, this module binds directly to the
//! `extern "C" md_aec3_*` symbols compiled by `build.rs`. When disabled, it provides a
//! zero-overhead compile-time no-op placeholder with the exact same public API.

#![allow(unsafe_code)]

#[cfg(feature = "bundled-aec3")]
use core::ffi::c_int;
#[cfg(feature = "bundled-aec3")]
use core::ptr::NonNull;

/// Fixed 10 ms frame length at 48 kHz expected by `md_aec3_*`.
pub const AEC3_SAMPLE_RATE_HZ: i32 = 48_000;
/// Number of samples per channel in a 10 ms AEC3 frame (`480` @ 48 kHz).
pub const AEC3_FRAME_SAMPLES: usize = 480;
/// Default idle timeout before lazily destroying the AEC3 instance (~1.4 MiB saved).
pub const DEFAULT_AEC3_IDLE_RELEASE_US: i64 = 30_000_000;

/// Configuration for [`Aec3Processor`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Aec3Config {
    pub sample_rate_hz: i32,
    pub render_channels: i32,
    pub capture_channels: i32,
    pub idle_release_us: i64,
}

impl Default for Aec3Config {
    fn default() -> Self {
        Self {
            sample_rate_hz: AEC3_SAMPLE_RATE_HZ,
            render_channels: 1,
            capture_channels: 1,
            idle_release_us: DEFAULT_AEC3_IDLE_RELEASE_US,
        }
    }
}

/// Runtime telemetry exported by `md_aec3_get_metrics`.
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct Aec3Metrics {
    pub delay_ms: i32,
    pub erle_db: f32,
}

/// Lifecycle statistics for lazy allocation / 30 s idle release tracking.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Aec3LifecycleStats {
    pub create_count: u64,
    pub idle_release_count: u64,
    pub render_frames_analyzed: u64,
    pub capture_frames_processed: u64,
}

/// Errors returned by [`Aec3Processor`] operations.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Aec3Error {
    InvalidConfig,
    AllocationFailed,
    InvalidFrameLength { expected: usize, actual: usize },
}

#[cfg(feature = "bundled-aec3")]
#[repr(C)]
struct MdAec3Opaque {
    _private: [u8; 0],
}

#[cfg(feature = "bundled-aec3")]
extern "C" {
    fn md_aec3_create(
        sample_rate_hz: c_int,
        render_channels: c_int,
        capture_channels: c_int,
    ) -> *mut MdAec3Opaque;
    fn md_aec3_destroy(handle: *mut MdAec3Opaque);
    fn md_aec3_reset(handle: *mut MdAec3Opaque);
    fn md_aec3_set_stream_delay_ms(handle: *mut MdAec3Opaque, delay_ms: c_int);
    fn md_aec3_analyze_render(handle: *mut MdAec3Opaque, render_10ms: *const f32);
    fn md_aec3_process_capture(
        handle: *mut MdAec3Opaque,
        capture_10ms: *mut f32,
        is_saturated: c_int,
    );
    fn md_aec3_get_metrics(
        handle: *const MdAec3Opaque,
        out_delay_ms: *mut c_int,
        out_erle_db: *mut f32,
    );
}

/// Safe RAII wrapper around `MdAec3Handle*` with lazy initialization and 30 s idle release.
pub struct Aec3Processor {
    cfg: Aec3Config,
    #[cfg(feature = "bundled-aec3")]
    handle: Option<NonNull<MdAec3Opaque>>,
    #[cfg(not(feature = "bundled-aec3"))]
    active_stub: bool,
    last_active_mono_us: Option<i64>,
    stream_delay_ms: i32,
    stats: Aec3LifecycleStats,
}

#[cfg(feature = "bundled-aec3")]
// SAFETY: Each `Aec3Processor` exclusively owns its opaque `MdAec3Opaque` instance and
// never aliases the underlying pointer across threads; moving ownership to another thread
// is safe because `midisplay_aec3.cc` holds no thread-local state.
unsafe impl Send for Aec3Processor {}

impl Aec3Processor {
    /// Returns `true` if compiled with the `bundled-aec3` static C++17 engine.
    #[inline]
    pub const fn is_bundled() -> bool {
        cfg!(feature = "bundled-aec3")
    }

    /// Creates a new [`Aec3Processor`] and eagerly initializes the underlying engine.
    pub fn new(cfg: Aec3Config) -> Result<Self, Aec3Error> {
        let mut proc = Self::new_lazy(cfg)?;
        proc.ensure_initialized()?;
        Ok(proc)
    }

    /// Creates a lazily initialized [`Aec3Processor`] without allocating AEC3 buffers until first use.
    pub fn new_lazy(cfg: Aec3Config) -> Result<Self, Aec3Error> {
        if cfg.sample_rate_hz <= 0
            || cfg.sample_rate_hz % 100 != 0
            || cfg.render_channels <= 0
            || cfg.capture_channels <= 0
            || cfg.render_channels > 2
            || cfg.capture_channels > 2
        {
            return Err(Aec3Error::InvalidConfig);
        }
        Ok(Self {
            cfg,
            #[cfg(feature = "bundled-aec3")]
            handle: None,
            #[cfg(not(feature = "bundled-aec3"))]
            active_stub: false,
            last_active_mono_us: None,
            stream_delay_ms: 0,
            stats: Aec3LifecycleStats::default(),
        })
    }

    #[inline]
    pub fn config(&self) -> Aec3Config {
        self.cfg
    }

    #[inline]
    pub fn stats(&self) -> Aec3LifecycleStats {
        self.stats
    }

    #[inline]
    pub fn is_allocated(&self) -> bool {
        #[cfg(feature = "bundled-aec3")]
        {
            self.handle.is_some()
        }
        #[cfg(not(feature = "bundled-aec3"))]
        {
            self.active_stub
        }
    }

    #[inline]
    fn frame_samples_per_channel(&self) -> usize {
        (self.cfg.sample_rate_hz / 100) as usize
    }

    /// Ensures the native AEC3 engine is instantiated.
    pub fn ensure_initialized(&mut self) -> Result<(), Aec3Error> {
        #[cfg(feature = "bundled-aec3")]
        {
            if self.handle.is_some() {
                return Ok(());
            }
            // SAFETY: `cfg` fields are validated positive in `new_lazy`. `md_aec3_create`
            // returns either a valid newly heap-allocated `MdAec3Opaque*` or null on failure.
            let raw = unsafe {
                md_aec3_create(
                    self.cfg.sample_rate_hz as c_int,
                    self.cfg.render_channels as c_int,
                    self.cfg.capture_channels as c_int,
                )
            };
            let nn = NonNull::new(raw).ok_or(Aec3Error::AllocationFailed)?;
            self.handle = Some(nn);
            self.stats.create_count = self.stats.create_count.saturating_add(1);
            if self.stream_delay_ms > 0 {
                // SAFETY: `nn` is valid and owned exclusively by `self`.
                unsafe {
                    md_aec3_set_stream_delay_ms(nn.as_ptr(), self.stream_delay_ms as c_int);
                }
            }
            Ok(())
        }
        #[cfg(not(feature = "bundled-aec3"))]
        {
            if !self.active_stub {
                self.active_stub = true;
                self.stats.create_count = self.stats.create_count.saturating_add(1);
            }
            Ok(())
        }
    }

    /// Resets adaptive filter state without releasing backing buffers.
    pub fn reset(&mut self) {
        #[cfg(feature = "bundled-aec3")]
        if let Some(nn) = self.handle {
            // SAFETY: `nn` is a valid non-null handle exclusively owned by `self`.
            unsafe {
                md_aec3_reset(nn.as_ptr());
            }
        }
    }

    /// Sets the expected render-to-capture acoustic stream delay in milliseconds (clamped `0..=500`).
    pub fn set_stream_delay_ms(&mut self, delay_ms: i32) {
        let clamped = delay_ms.clamp(0, 500);
        self.stream_delay_ms = clamped;
        #[cfg(feature = "bundled-aec3")]
        if let Some(nn) = self.handle {
            // SAFETY: `nn` is a valid non-null handle exclusively owned by `self`.
            unsafe {
                md_aec3_set_stream_delay_ms(nn.as_ptr(), clamped as c_int);
            }
        }
    }

    /// Sets stream delay from Sync Playout microphone capture latency and render margin (RUST_CORE_SPEC §5.7.2).
    pub fn set_aligned_stream_delay_us(&mut self, mic_capture_latency_us: u32, render_margin_us: u32) {
        let total_ms = ((u64::from(mic_capture_latency_us) + u64::from(render_margin_us) + 500) / 1_000) as i32;
        self.set_stream_delay_ms(total_ms);
    }

    /// Feeds one 10 ms render reference frame (`480 * render_channels` samples @ 48 kHz) into AEC3.
    pub fn analyze_render(
        &mut self,
        render_10ms: &[f32],
        now_mono_us: i64,
    ) -> Result<(), Aec3Error> {
        let expected = self.frame_samples_per_channel() * (self.cfg.render_channels as usize);
        if render_10ms.len() != expected {
            return Err(Aec3Error::InvalidFrameLength {
                expected,
                actual: render_10ms.len(),
            });
        }
        self.ensure_initialized()?;
        self.last_active_mono_us = Some(now_mono_us);
        self.stats.render_frames_analyzed = self.stats.render_frames_analyzed.saturating_add(1);

        #[cfg(feature = "bundled-aec3")]
        if let Some(nn) = self.handle {
            // SAFETY: `nn` is exclusively owned by `self`, and `render_10ms.len() == expected`
            // guarantees `render_10ms.as_ptr()` is valid for reading `frame_samples * render_channels` floats.
            unsafe {
                md_aec3_analyze_render(nn.as_ptr(), render_10ms.as_ptr());
            }
        }
        Ok(())
    }

    /// Processes one 10 ms microphone capture frame in-place to cancel loudspeaker echo.
    pub fn process_capture(
        &mut self,
        capture_10ms: &mut [f32],
        is_saturated: bool,
        now_mono_us: i64,
    ) -> Result<(), Aec3Error> {
        let expected = self.frame_samples_per_channel() * (self.cfg.capture_channels as usize);
        if capture_10ms.len() != expected {
            return Err(Aec3Error::InvalidFrameLength {
                expected,
                actual: capture_10ms.len(),
            });
        }
        self.ensure_initialized()?;
        self.last_active_mono_us = Some(now_mono_us);
        self.stats.capture_frames_processed = self.stats.capture_frames_processed.saturating_add(1);

        #[cfg(feature = "bundled-aec3")]
        if let Some(nn) = self.handle {
            // SAFETY: `nn` is exclusively owned by `self`, and `capture_10ms.len() == expected`
            // guarantees `capture_10ms.as_mut_ptr()` is valid for reading/writing `frame_samples * capture_channels` floats.
            unsafe {
                md_aec3_process_capture(
                    nn.as_ptr(),
                    capture_10ms.as_mut_ptr(),
                    c_int::from(is_saturated),
                );
            }
        }
        #[cfg(not(feature = "bundled-aec3"))]
        let _ = is_saturated;

        Ok(())
    }

    /// Reads estimated acoustic delay (ms) and ERLE (dB) from the active AEC3 instance.
    pub fn metrics(&self) -> Aec3Metrics {
        #[cfg(feature = "bundled-aec3")]
        {
            if let Some(nn) = self.handle {
                let mut delay_ms: c_int = 0;
                let mut erle_db: f32 = 0.0;
                // SAFETY: `nn` is valid for reads; `delay_ms` and `erle_db` are valid aligned stack outputs.
                unsafe {
                    md_aec3_get_metrics(nn.as_ptr(), &mut delay_ms, &mut erle_db);
                }
                return Aec3Metrics {
                    delay_ms,
                    erle_db,
                };
            }
            Aec3Metrics::default()
        }
        #[cfg(not(feature = "bundled-aec3"))]
        {
            Aec3Metrics {
                delay_ms: self.stream_delay_ms,
                erle_db: 0.0,
            }
        }
    }

    /// Releases the underlying ~1.4 MiB AEC3 buffers if idle for at least `cfg.idle_release_us` (default 30 s).
    /// Returns `true` if a release occurred.
    pub fn maybe_release_idle(&mut self, now_mono_us: i64) -> bool {
        if !self.is_allocated() || self.cfg.idle_release_us <= 0 {
            return false;
        }
        let Some(last) = self.last_active_mono_us else {
            return false;
        };
        if now_mono_us.saturating_sub(last) >= self.cfg.idle_release_us {
            self.release_now();
            self.stats.idle_release_count = self.stats.idle_release_count.saturating_add(1);
            return true;
        }
        false
    }

    /// Immediately releases the underlying AEC3 instance while keeping configuration.
    pub fn release_now(&mut self) {
        #[cfg(feature = "bundled-aec3")]
        if let Some(nn) = self.handle.take() {
            // SAFETY: `nn` was created by `md_aec3_create` and is destroyed exactly once here.
            unsafe {
                md_aec3_destroy(nn.as_ptr());
            }
        }
        #[cfg(not(feature = "bundled-aec3"))]
        {
            self.active_stub = false;
        }
        self.last_active_mono_us = None;
    }
}

impl Drop for Aec3Processor {
    fn drop(&mut self) {
        self.release_now();
    }
}
