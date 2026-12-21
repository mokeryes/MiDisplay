//! UDP 49530 single-socket media demultiplexer: 4-byte magic dispatch to `MDA1` (32 B v2
//! header), `MDA2` (40 B v3 header, routed by `(SourceHostShortId, StreamKind)`), `MDK1`
//! (1000 Hz mouse micro-frames, reserved) and `MDV1` (Phase 6 reserved).
//!
//! Only header-level work happens here; authentication/decryption/decoding stays in
//! `midisplay-crypto` / `midisplay-audio` (the net crate must not depend on the audio crate).

use crate::error::{NetError, NetResult};
use midisplay_proto::{
    Mda2FrameHeader, MAGIC_AUDIO_V1, MAGIC_AUDIO_V2, MAGIC_KVM_V1, MAGIC_VIDEO_TELEPORT_RESERVED,
};
use std::collections::HashMap;

/// `MDA1` header length (24 B authenticated prefix + 8 B `AuthTag64`).
pub const MDA1_HEADER_LEN: usize = 32;
/// `MDA2` header length.
pub const MDA2_HEADER_LEN: usize = Mda2FrameHeader::WIRE_SIZE;
/// Maximum accepted `MDA2` datagram (`40 + 1192`, below the IPv6 minimum MTU).
pub const MDA2_MAX_DATAGRAM: usize = midisplay_crypto::aead::MDA2_MAX_FRAME_LEN;
/// Largest datagram the media socket handles (receive buffer size hint).
pub const MEDIA_MAX_DATAGRAM: usize = 1500;

/// `MDA2` `VerFlagsCodec` bit 4: `E` (always `1` for v3).
pub const MDA2_VFC_E_BIT: u8 = 0x10;
/// `MDA2` `StreamKind`: host system audio.
pub const STREAM_KIND_HOST_SYSTEM_AUDIO: u8 = 0x01;
/// `MDA2` `StreamKind`: global active microphone.
pub const STREAM_KIND_GLOBAL_ACTIVE_MIC: u8 = 0x02;

/// Class of a media datagram selected by its first four bytes.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum MediaKind {
    Mda1,
    Mda2,
    Mdk1,
    Mdv1Reserved,
}

/// Classifies a datagram by magic without validating the rest.
pub fn classify_media(datagram: &[u8]) -> Option<MediaKind> {
    let magic: [u8; 4] = datagram.get(..4)?.try_into().ok()?;
    match magic {
        MAGIC_AUDIO_V1 => Some(MediaKind::Mda1),
        MAGIC_AUDIO_V2 => Some(MediaKind::Mda2),
        MAGIC_KVM_V1 => Some(MediaKind::Mdk1),
        MAGIC_VIDEO_TELEPORT_RESERVED => Some(MediaKind::Mdv1Reserved),
        _ => None,
    }
}

/// `MDA2` routing key (`SourceHostShortId`, `StreamKind`).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct Mda2RouteKey {
    pub source_host_short_id: u32,
    pub stream_kind: u8,
}

impl Mda2RouteKey {
    pub const fn new(source_host_short_id: u32, stream_kind: u8) -> Self {
        Self {
            source_host_short_id,
            stream_kind,
        }
    }

    /// Key of a parsed header.
    pub const fn of(h: &Mda2FrameHeader) -> Self {
        Self::new(h.source_host_short_id, h.stream_kind)
    }
}

/// Reads the `MDA2` routing key straight from the raw datagram (no allocation, no parsing of
/// the rest of the header). Returns `None` if `datagram` is shorter than 12 bytes or not `MDA2`.
pub fn peek_mda2_route_key(datagram: &[u8]) -> Option<Mda2RouteKey> {
    if datagram.len() < 12 || datagram[..4] != MAGIC_AUDIO_V2 {
        return None;
    }
    Some(Mda2RouteKey::new(
        u32::from_be_bytes([datagram[8], datagram[9], datagram[10], datagram[11]]),
        datagram[5],
    ))
}

/// Demultiplexed media datagram borrowing the receive buffer.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum MediaDatagram<'a> {
    /// Legacy v2 audio (`raw` = full datagram incl. 32-byte header).
    Mda1 { raw: &'a [u8] },
    /// v3 sync-playout audio with parsed 40-byte header. `raw` = full datagram (the AAD is
    /// `raw[..32]`, payload `raw[40..]`).
    Mda2 {
        header: Mda2FrameHeader,
        key: Mda2RouteKey,
        raw: &'a [u8],
    },
    /// Reserved `MDK1` mouse micro-frame (opaque to the net crate).
    Mdk1 { raw: &'a [u8] },
    /// Reserved Phase 6 `MDV1` window teleport frame.
    Mdv1 { raw: &'a [u8] },
}

impl MediaDatagram<'_> {
    /// Class of the datagram.
    pub fn kind(&self) -> MediaKind {
        match self {
            Self::Mda1 { .. } => MediaKind::Mda1,
            Self::Mda2 { .. } => MediaKind::Mda2,
            Self::Mdk1 { .. } => MediaKind::Mdk1,
            Self::Mdv1 { .. } => MediaKind::Mdv1Reserved,
        }
    }
}

/// Parses and classifies a UDP 49530 datagram by its 4-byte magic.
///
/// Applies header-level protocol rules: `MDA1 >= 32 B`, `MDA2 >= 40 B` and `<= 1232 B`,
/// `Ver == 0b10`, and **`E == 0` ⇒ drop** (spec §3.4.3).
pub fn demux_media(datagram: &[u8]) -> NetResult<MediaDatagram<'_>> {
    let kind = classify_media(datagram).ok_or_else(|| {
        let mut m = [0u8; 4];
        let n = datagram.len().min(4);
        m[..n].copy_from_slice(&datagram[..n]);
        NetError::InvalidMagic(m)
    })?;
    match kind {
        MediaKind::Mda1 => {
            if datagram.len() < MDA1_HEADER_LEN {
                return Err(NetError::Truncated {
                    expected: MDA1_HEADER_LEN,
                    actual: datagram.len(),
                });
            }
            Ok(MediaDatagram::Mda1 { raw: datagram })
        }
        MediaKind::Mda2 => {
            if datagram.len() < MDA2_HEADER_LEN {
                return Err(NetError::Truncated {
                    expected: MDA2_HEADER_LEN,
                    actual: datagram.len(),
                });
            }
            if datagram.len() > MDA2_MAX_DATAGRAM {
                return Err(NetError::InvalidLength(datagram.len()));
            }
            let header = Mda2FrameHeader::decode(datagram)?;
            if header.ver_flags_codec & MDA2_VFC_E_BIT == 0 {
                return Err(NetError::MediaDropped("MDA2 E bit cleared"));
            }
            Ok(MediaDatagram::Mda2 {
                key: Mda2RouteKey::of(&header),
                header,
                raw: datagram,
            })
        }
        MediaKind::Mdk1 => Ok(MediaDatagram::Mdk1 { raw: datagram }),
        MediaKind::Mdv1Reserved => Ok(MediaDatagram::Mdv1 { raw: datagram }),
    }
}

/// Where a demultiplexed datagram should be delivered.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MediaRoute {
    Mda1(u32),
    Mda2(u32),
    Mdk1(u32),
    /// Valid datagram with no registered sink (counted, then dropped by the caller).
    Unrouted(MediaKind),
}

/// Routing table from datagram class / `MDA2` key to an opaque sink id owned by the caller
/// (typically a render-slot index in the runtime).
#[derive(Clone, Debug, Default)]
pub struct MediaRouter {
    mda1: Option<u32>,
    mdk1: Option<u32>,
    mda2: HashMap<Mda2RouteKey, u32>,
    dropped: u64,
}

impl MediaRouter {
    pub fn new() -> Self {
        Self::default()
    }

    /// Registers the single legacy `MDA1` sink.
    pub fn set_mda1_sink(&mut self, sink: Option<u32>) {
        self.mda1 = sink;
    }

    /// Registers the reserved `MDK1` sink.
    pub fn set_mdk1_sink(&mut self, sink: Option<u32>) {
        self.mdk1 = sink;
    }

    /// Registers (or replaces) the sink of an `MDA2` stream.
    pub fn register_mda2(&mut self, key: Mda2RouteKey, sink: u32) -> Option<u32> {
        self.mda2.insert(key, sink)
    }

    /// Removes an `MDA2` route.
    pub fn unregister_mda2(&mut self, key: &Mda2RouteKey) -> Option<u32> {
        self.mda2.remove(key)
    }

    /// Number of datagrams that were not routed or were dropped by [`Self::route_datagram`].
    pub fn dropped(&self) -> u64 {
        self.dropped
    }

    /// Routes an already demultiplexed datagram.
    pub fn route(&mut self, d: &MediaDatagram<'_>) -> MediaRoute {
        let r = match d {
            MediaDatagram::Mda1 { .. } => self.mda1.map(MediaRoute::Mda1),
            MediaDatagram::Mda2 { key, .. } => self.mda2.get(key).copied().map(MediaRoute::Mda2),
            MediaDatagram::Mdk1 { .. } => self.mdk1.map(MediaRoute::Mdk1),
            MediaDatagram::Mdv1 { .. } => None,
        };
        r.unwrap_or_else(|| {
            self.dropped += 1;
            MediaRoute::Unrouted(d.kind())
        })
    }

    /// Demultiplexes and routes in one step; malformed datagrams count as dropped.
    pub fn route_datagram(&mut self, datagram: &[u8]) -> NetResult<MediaRoute> {
        match demux_media(datagram) {
            Ok(d) => Ok(self.route(&d)),
            Err(e) => {
                self.dropped += 1;
                Err(e)
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn mda2(short: u32, kind: u8, seq: u32, vfc: u8, payload: usize) -> Vec<u8> {
        let h = Mda2FrameHeader {
            ver_flags_codec: vfc,
            stream_kind: kind,
            frame_samples: 240,
            source_host_short_id: short,
            seq_num: seq,
            unified_capture_ts_us: 7_265_431_250,
            group_playout_delay_us: 85_000,
            sync_epoch: 3,
            sync_flags: 0x11,
            clk_epoch_low8: 1,
            auth_tag64: [0; 8],
        };
        let mut v = h.encode_to_array().to_vec();
        v.extend(std::iter::repeat(0u8).take(payload));
        v
    }

    fn mda1(len: usize) -> Vec<u8> {
        let mut v = b"MDA1".to_vec();
        v.resize(len, 0);
        v
    }

    #[test]
    fn classification_by_magic() {
        assert_eq!(classify_media(b"MDA1...."), Some(MediaKind::Mda1));
        assert_eq!(classify_media(b"MDA2...."), Some(MediaKind::Mda2));
        assert_eq!(classify_media(b"MDK1"), Some(MediaKind::Mdk1));
        assert_eq!(classify_media(b"MDV1"), Some(MediaKind::Mdv1Reserved));
        assert_eq!(classify_media(b"MDP1"), None);
        assert_eq!(classify_media(b"MD"), None);
    }

    #[test]
    fn mda2_golden_header_demuxes_with_route_key() {
        let d = mda2(
            0x4679_AD09,
            STREAM_KIND_HOST_SYSTEM_AUDIO,
            0x1F40,
            0x98,
            960,
        );
        assert_eq!(d.len(), 1000);
        let MediaDatagram::Mda2 { header, key, raw } = demux_media(&d).unwrap() else {
            panic!()
        };
        assert_eq!(key, Mda2RouteKey::new(0x4679_AD09, 1));
        assert_eq!(header.seq_num, 0x1F40);
        assert_eq!(raw.len(), 1000);
        assert_eq!(peek_mda2_route_key(&d), Some(key));
        assert_eq!(peek_mda2_route_key(&d[..11]), None);
        assert_eq!(peek_mda2_route_key(b"MDA1xxxxxxxxxxxx"), None);
    }

    #[test]
    fn mda2_rules_e_bit_version_and_sizes() {
        // E = 0 must be dropped
        let no_e = mda2(1, 1, 1, 0x88, 10);
        assert_eq!(
            demux_media(&no_e),
            Err(NetError::MediaDropped("MDA2 E bit cleared"))
        );
        // Ver != 2
        let v1 = mda2(1, 1, 1, 0x58, 10);
        assert!(matches!(demux_media(&v1), Err(NetError::Wire(_))));
        // truncated / too large
        assert!(matches!(
            demux_media(&mda2(1, 1, 1, 0x98, 0)[..39]),
            Err(NetError::Truncated {
                expected: 40,
                actual: 39
            })
        ));
        assert!(
            demux_media(&mda2(1, 1, 1, 0x98, 0)).is_ok(),
            "DTX 40 B frame"
        );
        assert!(matches!(
            demux_media(&mda2(1, 1, 1, 0x98, 1300)),
            Err(NetError::InvalidLength(_))
        ));
        assert!(demux_media(&mda2(1, 1, 1, 0x98, 1192)).is_ok());
    }

    #[test]
    fn mda1_mdk1_mdv1_and_garbage() {
        assert!(matches!(
            demux_media(&mda1(32)).unwrap(),
            MediaDatagram::Mda1 { .. }
        ));
        assert!(matches!(
            demux_media(&mda1(31)),
            Err(NetError::Truncated {
                expected: 32,
                actual: 31
            })
        ));
        assert!(matches!(
            demux_media(b"MDK1\x01\x02").unwrap(),
            MediaDatagram::Mdk1 { .. }
        ));
        assert!(matches!(
            demux_media(b"MDV1").unwrap(),
            MediaDatagram::Mdv1 { .. }
        ));
        assert!(matches!(
            demux_media(b"MDC1xxxx"),
            Err(NetError::InvalidMagic(_))
        ));
        assert!(matches!(demux_media(b""), Err(NetError::InvalidMagic(_))));
    }

    #[test]
    fn router_routes_mda2_by_host_and_stream_kind() {
        let mut r = MediaRouter::new();
        let a_sys = Mda2RouteKey::new(0xAAAA_0001, STREAM_KIND_HOST_SYSTEM_AUDIO);
        let a_mic = Mda2RouteKey::new(0xAAAA_0001, STREAM_KIND_GLOBAL_ACTIVE_MIC);
        let b_sys = Mda2RouteKey::new(0xBBBB_0002, STREAM_KIND_HOST_SYSTEM_AUDIO);
        assert_eq!(r.register_mda2(a_sys, 10), None);
        r.register_mda2(a_mic, 11);
        r.register_mda2(b_sys, 12);
        r.set_mda1_sink(Some(1));
        r.set_mdk1_sink(Some(2));

        let p = |h, k| mda2(h, k, 5, 0x98, 4);
        assert_eq!(
            r.route_datagram(&p(0xAAAA_0001, 1)).unwrap(),
            MediaRoute::Mda2(10)
        );
        assert_eq!(
            r.route_datagram(&p(0xAAAA_0001, 2)).unwrap(),
            MediaRoute::Mda2(11)
        );
        assert_eq!(
            r.route_datagram(&p(0xBBBB_0002, 1)).unwrap(),
            MediaRoute::Mda2(12)
        );
        assert_eq!(
            r.route_datagram(&p(0xBBBB_0002, 2)).unwrap(),
            MediaRoute::Unrouted(MediaKind::Mda2)
        );
        assert_eq!(r.route_datagram(&mda1(40)).unwrap(), MediaRoute::Mda1(1));
        assert_eq!(r.route_datagram(b"MDK1abcd").unwrap(), MediaRoute::Mdk1(2));
        assert_eq!(
            r.route_datagram(b"MDV1abcd").unwrap(),
            MediaRoute::Unrouted(MediaKind::Mdv1Reserved)
        );
        assert_eq!(r.dropped(), 2);
        assert!(r.route_datagram(b"junk").is_err());
        assert_eq!(r.dropped(), 3);
        assert_eq!(r.unregister_mda2(&a_mic), Some(11));
        assert_eq!(
            r.route_datagram(&p(0xAAAA_0001, 2)).unwrap(),
            MediaRoute::Unrouted(MediaKind::Mda2)
        );
        r.set_mda1_sink(None);
        assert_eq!(
            r.route_datagram(&mda1(32)).unwrap(),
            MediaRoute::Unrouted(MediaKind::Mda1)
        );
    }
}
