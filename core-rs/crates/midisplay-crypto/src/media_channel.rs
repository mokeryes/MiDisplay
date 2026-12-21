//! Transitional 0x40 media channel. Only public X25519 material is sent.
//! The legacy hello values are public session salts, never media secrets.
//! Peer identity still depends on the control channel.
use crate::{CipherSuiteId, MediaAead, ReplayWindow512};
use std::sync::Mutex;
use std::sync::OnceLock;
use x25519_dalek::{PublicKey, StaticSecret};
use zeroize::Zeroizing;

pub struct MediaChannel {
    tx: MediaAead,
    rx: MediaAead,
    replay: Mutex<ReplayWindow512>,
    probes: Mutex<ReplayWindow512>,
    last_tx: std::sync::atomic::AtomicU32,
}

fn process_key() -> &'static StaticSecret {
    static SECRET: OnceLock<StaticSecret> = OnceLock::new();
    SECRET.get_or_init(|| StaticSecret::from(*crate::X25519StaticKey::generate().secret_bytes()))
}

fn direction(secret: &[u8; 32], sender: &[u8], receiver: &[u8]) -> Option<MediaAead> {
    let mut salt = [0; 32];
    salt[..16].copy_from_slice(sender);
    salt[16..].copy_from_slice(receiver);
    let mut key = Zeroizing::new([0; 32]);
    hkdf::Hkdf::<sha2::Sha256>::new(Some(&salt), secret)
        .expand(b"MiDisplay/mda2-aead-v1/system", &mut *key)
        .ok()?;
    Some(MediaAead::from_raw_key(
        CipherSuiteId::ChaCha20Poly1305,
        *key,
    ))
}

impl MediaChannel {
    pub fn public_key() -> [u8; 32] {
        PublicKey::from(process_key()).to_bytes()
    }

    pub fn new(a: &[u8], b: &[u8], bytes: &[u8]) -> Option<Self> {
        if a.len() != 16
            || b.len() != 16
            || bytes.len() != 64
            || a == b
            || a == [0; 16]
            || b == [0; 16]
        {
            return None;
        }
        let mut public = [0; 32];
        for (out, pair) in public.iter_mut().zip(bytes.chunks_exact(2)) {
            if !pair.iter().all(u8::is_ascii_hexdigit) {
                return None;
            }
            *out = u8::from_str_radix(std::str::from_utf8(pair).ok()?, 16).ok()?;
        }
        let shared = process_key().diffie_hellman(&PublicKey::from(public));
        if !shared.was_contributory() {
            return None;
        }

        Some(Self {
            last_tx: std::sync::atomic::AtomicU32::new(0),
            tx: direction(shared.as_bytes(), a, b)?,
            rx: direction(shared.as_bytes(), b, a)?,
            replay: Mutex::new(ReplayWindow512::new()),
            probes: Mutex::new(ReplayWindow512::new()),
        })
    }

    pub fn seal(&self, p: &mut [u8], sequence: u32) -> bool {
        if p.len() < 40
            || p[5] == 0xfe
            || sequence == 0
            || sequence >= 1 << 31
            || self
                .last_tx
                .fetch_max(sequence, std::sync::atomic::Ordering::Relaxed)
                >= sequence
        {
            return false;
        }
        p[12..16].copy_from_slice(&sequence.to_be_bytes());
        self.tx.seal_mda2_in_place(p, p.len() - 40).is_ok()
    }

    /// Stream 0xfe is a distinct nonce domain. Probes must never consume
    /// audio packet numbers (the jitter buffer would mistake that for loss).
    pub fn seal_probe(&self, p: &mut [u8; 100]) -> bool {
        use std::sync::atomic::{AtomicU32, Ordering::Relaxed};
        static NEXT: AtomicU32 = AtomicU32::new(1);
        if p[5] != 0xfe {
            return false;
        }
        let Ok(seq) = NEXT.fetch_update(Relaxed, Relaxed, |n| (n < 1 << 31).then_some(n + 1))
        else {
            return false;
        };
        p[12..16].copy_from_slice(&seq.to_be_bytes());
        self.tx.seal_mda2_in_place(p, 60).is_ok()
    }

    pub fn open(&self, p: &mut [u8]) -> bool {
        let window = if p.get(5) == Some(&0xfe) {
            &self.probes
        } else {
            &self.replay
        };
        window
            .lock()
            .is_ok_and(|mut replay| self.rx.open_mda2_in_place(p, &mut replay).is_ok())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn two_hosts_authenticate_before_delivery_and_reject_duplicates() {
        let a = [1; 16];
        let b = [2; 16];
        let other = StaticSecret::from([42; 32]);
        let public = PublicKey::from(&other);
        let hex: String = public
            .as_bytes()
            .iter()
            .map(|b| format!("{b:02x}"))
            .collect();

        let tx = MediaChannel::new(&a, &b, hex.as_bytes()).unwrap();
        let secret = other.diffie_hellman(&PublicKey::from(MediaChannel::public_key()));
        let rx = MediaChannel {
            tx: direction(secret.as_bytes(), &b, &a).unwrap(),
            rx: direction(secret.as_bytes(), &a, &b).unwrap(),
            replay: Mutex::new(ReplayWindow512::new()),
            probes: Mutex::new(ReplayWindow512::new()),
            last_tx: std::sync::atomic::AtomicU32::new(0),
        };
        let mut frame = [0; 1000];
        frame[..5].copy_from_slice(b"MDA2\x98");
        frame[40..].fill(42);
        assert!(tx.seal(&mut frame, 1));
        assert!(!tx.seal(&mut frame, 1));
        assert_ne!(&frame[40..], &[42; 960]);
        let mut bad = frame;
        bad[50] ^= 1;
        assert!(!rx.open(&mut bad));
        let mut duplicate = frame;
        assert!(!tx.open(&mut frame));
        assert!(rx.open(&mut frame));
        assert_eq!(&frame[40..], &[42; 960]);
        assert!(!rx.open(&mut duplicate));
        assert!(rx.seal(&mut frame, 1));
        assert!(tx.open(&mut frame));
    }
}
