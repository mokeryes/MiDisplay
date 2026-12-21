//! Negotiated fileChunkVersion=3 adapter for the existing 0x28 stream.
//! Keep entry ID and logical length visible for pause/resume accounting.
//! Whole-file SHA-256 remains a second check across chunk boundaries.
use midisplay_synergy::{
    AdaptiveLz4Codec, HashAlgorithm, StreamHasher, TransferProtocolMode, CHUNK_FLAG_RAW,
};
pub const MAX: usize = 256 * 1024;
pub const HEADER: usize = 41;

pub fn transform(input: &[u8], out: &mut [u8], decode: bool) -> Option<usize> {
    let digest = |bytes: &[u8]| StreamHasher::hash_oneshot(HashAlgorithm::Blake3, bytes).bytes;
    if decode {
        if !(HEADER + 1..=HEADER + MAX).contains(&input.len()) {
            return None;
        }
        let size = u32::from_be_bytes(input[4..8].try_into().ok()?) as usize;
        if !(1..=MAX).contains(&size)
            || out.len() < size + 4
            || !matches!(input[8], 0 | CHUNK_FLAG_RAW)
        {
            return None;
        }
        let data = AdaptiveLz4Codec::decompress_chunk(&input[HEADER..], input[8], size).ok()?;
        if data.len() != size || digest(&data) != input[9..HEADER] {
            return None;
        }
        out[..4].copy_from_slice(&input[..4]);
        out[4..size + 4].copy_from_slice(&data);
        Some(size + 4)
    } else {
        if !(5..=MAX + 4).contains(&input.len()) {
            return None;
        }
        let data = &input[4..];
        let (body, flags) =
            AdaptiveLz4Codec::new_for_batch(TransferProtocolMode::V3).compress_chunk(data);
        let n = HEADER + body.len();
        if out.len() < n {
            return None;
        }
        out[..4].copy_from_slice(&input[..4]);
        out[4..8].copy_from_slice(&(data.len() as u32).to_be_bytes());
        out[8] = flags;
        out[9..HEADER].copy_from_slice(&digest(data));
        out[HEADER..n].copy_from_slice(&body);
        Some(n)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn raw_and_compressed_frames_are_bounded_and_verified() {
        for n in [1, 65536, MAX] {
            let mut src = vec![7; n + 4];
            src[..4].copy_from_slice(&42u32.to_be_bytes());
            let mut wire = vec![0; n + HEADER];
            let mut dst = vec![0; n + 4];
            let size = transform(&src, &mut wire, false).unwrap();
            wire.truncate(size);
            if n > 1 {
                assert!(size < n);
            }
            assert_eq!(transform(&wire, &mut dst, true), Some(n + 4));
            assert_eq!(src, dst);
            wire[11] ^= 1;
            assert_eq!(transform(&wire, &mut dst, true), None);
            wire[4..8].fill(255);
            assert_eq!(transform(&wire, &mut dst, true), None);
        }
    }
}
