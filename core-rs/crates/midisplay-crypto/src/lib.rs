#![forbid(unsafe_code)]

//! Pure-Rust cryptography and trust primitives for the MiDisplay v3 protocol (M1).
//!
//! Modules:
//! - [`noise`]: `Noise_XX` / `Noise_IK` (25519 / ChaChaPoly / SHA256) handshake state machine.
//! - [`aead`]: `MDF3` (TCP) and `MDA2` (UDP) AEAD data-plane sessions.
//! - [`legacy`]: v2 `MDA1` / `MDC1` HMAC-SHA256-64 authentication.
//! - [`identity`]: Ed25519 identity, X25519 static key binding and P-256 v2 cross-signature.
//! - [`ticket`]: session tickets, single-use redemption and `EARLY` (0-RTT) key derivation.
//! - [`ncd`]: 24-byte `NCD1` node capability descriptor.

pub mod aead;
pub mod error;
pub mod identity;
pub mod legacy;
pub mod media_channel;
pub mod ncd;
pub mod noise;
pub mod ticket;

pub use aead::{AeadSession, Mdf3Frame, MediaAead};
pub use error::{CryptoError, Result};
pub use identity::{Ed25519Identity, P256LegacyIdentity, X25519StaticKey};
pub use ncd::NodeCapabilityDescriptor;
pub use noise::{
    compute_handshake_prologue, NoiseHandshake, NoiseOutcome, NoisePattern, NoiseSettings,
};
pub use ticket::{
    derive_early_key, is_msg_type_allowed_in_early, TicketContents, TicketReplayCache, TicketSealer,
};

use zeroize::Zeroize;

/// Noise handshake role (Initiator vs Responder).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum NoiseHandshakeRole {
    Initiator,
    Responder,
}

/// Supported v3 data-plane AEAD cipher suites.
#[repr(u8)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub enum CipherSuiteId {
    /// Default software & handshake suite (`Noise_*_25519_ChaChaPoly_SHA256`).
    #[default]
    ChaCha20Poly1305 = 0,
    /// Hardware-accelerated data-plane suite when both peers advertise `HW_AES`.
    Aes256Gcm = 1,
}

/// Direction tag for directional key derivation.
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum KeyDirection {
    InitiatorToResponder = 0x01,
    ResponderToInitiator = 0x02,
}

/// Directional session key slot for AEAD sessions (key bytes are zeroized on drop and redacted
/// from `Debug` output).
#[derive(Clone, PartialEq, Eq)]
pub struct SessionKeySlot {
    pub suite: CipherSuiteId,
    pub direction: KeyDirection,
    pub epoch: u32,
    pub key_bytes: [u8; 32],
    pub next_counter: u64,
}

impl SessionKeySlot {
    /// Creates a new key slot starting at counter `0`.
    pub const fn new(
        suite: CipherSuiteId,
        direction: KeyDirection,
        epoch: u32,
        key_bytes: [u8; 32],
    ) -> Self {
        Self {
            suite,
            direction,
            epoch,
            key_bytes,
            next_counter: 0,
        }
    }

    /// Maximum invocations per directional key (`2^31`) before forced rekey.
    pub const MAX_COUNTER: u64 = 1u64 << 31;

    /// Returns true when the slot must be rotated via `0x38 SessionRekey`.
    #[inline]
    pub const fn needs_rekey(&self) -> bool {
        self.next_counter >= Self::MAX_COUNTER
    }
}

impl core::fmt::Debug for SessionKeySlot {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("SessionKeySlot")
            .field("suite", &self.suite)
            .field("direction", &self.direction)
            .field("epoch", &self.epoch)
            .field("key_bytes", &"<redacted>")
            .field("next_counter", &self.next_counter)
            .finish()
    }
}

impl Drop for SessionKeySlot {
    fn drop(&mut self) {
        self.key_bytes.zeroize();
    }
}

/// 512-packet sliding anti-replay bitmap window (RFC 6479 style).
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct ReplayWindow512 {
    initialized: bool,
    top: u64,
    bits: [u64; 8],
}

impl ReplayWindow512 {
    pub const WINDOW_SIZE: u64 = 512;

    pub const fn new() -> Self {
        Self {
            initialized: false,
            top: 0,
            bits: [0; 8],
        }
    }

    /// Returns whether `seq` would be accepted by [`Self::check_and_set`], without mutating the
    /// window. Used to pre-filter packets *before* AEAD verification; the window must only be
    /// advanced (via `check_and_set`) after authentication succeeded.
    pub fn would_accept(&self, seq: u64) -> bool {
        if !self.initialized || seq > self.top {
            return true;
        }
        let offset = self.top - seq;
        if offset >= Self::WINDOW_SIZE {
            return false;
        }
        let word = (offset / 64) as usize;
        let bit = (offset % 64) as u32;
        (self.bits[word] & (1u64 << bit)) == 0
    }

    /// Checks whether `seq` is fresh and records it if accepted.
    pub fn check_and_set(&mut self, seq: u64) -> bool {
        if !self.initialized {
            self.initialized = true;
            self.top = seq;
            self.bits = [0; 8];
            self.bits[0] = 1;
            return true;
        }
        if seq > self.top {
            let shift = seq - self.top;
            if shift >= Self::WINDOW_SIZE {
                self.bits = [0; 8];
            } else {
                let word_shift = (shift / 64) as usize;
                let bit_shift = (shift % 64) as u32;
                let mut next = [0u64; 8];
                for i in (word_shift..8).rev() {
                    let mut val = self.bits[i - word_shift] << bit_shift;
                    if bit_shift > 0 && i > word_shift {
                        val |= self.bits[i - word_shift - 1] >> (64 - bit_shift);
                    }
                    next[i] = val;
                }
                self.bits = next;
            }
            self.top = seq;
            self.bits[0] |= 1;
            true
        } else {
            let offset = self.top - seq;
            if offset >= Self::WINDOW_SIZE {
                return false;
            }
            let word = (offset / 64) as usize;
            let bit = (offset % 64) as u32;
            let mask = 1u64 << bit;
            if (self.bits[word] & mask) != 0 {
                return false;
            }
            self.bits[word] |= mask;
            true
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn key_slot_rekey_threshold() {
        let mut slot = SessionKeySlot::new(
            CipherSuiteId::ChaCha20Poly1305,
            KeyDirection::InitiatorToResponder,
            1,
            [0xAA; 32],
        );
        assert!(!slot.needs_rekey());
        slot.next_counter = SessionKeySlot::MAX_COUNTER;
        assert!(slot.needs_rekey());
    }

    #[test]
    fn replay_window_rejects_duplicates_and_stale_packets() {
        let mut win = ReplayWindow512::new();
        assert!(win.check_and_set(10));
        assert!(!win.check_and_set(10));
        assert!(win.check_and_set(5));
        assert!(!win.check_and_set(5));
        assert!(win.check_and_set(600));
        assert!(!win.check_and_set(10)); // 600 - 10 >= 512 -> stale
        assert!(win.check_and_set(599));
    }
}
