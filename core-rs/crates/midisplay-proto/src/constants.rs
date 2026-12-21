//! Frozen port allocations and 4-byte wire magic constants.

/// UDP discovery beacon (`MDP1`) and clock probe (`MDC1`) port.
pub const PORT_DISCOVERY_UDP: u16 = 49527;
/// TCP control signaling port (`MDH2` / `MDF3`).
pub const PORT_CONTROL_TCP: u16 = 49528;
/// TCP bulk file transfer port (`P0 > P1 > P2` DRR).
pub const PORT_BULK_TCP: u16 = 49529;
/// Single multiplexed UDP realtime media port (`MDA1`/`MDA2`/`MDK1`/`MDV1`).
pub const PORT_MEDIA_UDP: u16 = 49530;

/// Discovery beacon magic (UDP 49527).
pub const MAGIC_DISCOVERY_V1: [u8; 4] = *b"MDP1";
/// Inline microsecond clock probe magic (UDP 49527).
pub const MAGIC_CLOCK_V1: [u8; 4] = *b"MDC1";
/// Handshake framing magic (TCP 49528/49529).
pub const MAGIC_HANDSHAKE_V2: [u8; 4] = *b"MDH2";
/// Encrypted TCP frame magic identifier.
pub const MAGIC_FRAME_V3: [u8; 4] = *b"MDF3";
/// Legacy v2 audio UDP datagram magic (32-byte header).
pub const MAGIC_AUDIO_V1: [u8; 4] = *b"MDA1";
/// v3 Sync Playout audio UDP datagram magic (40-byte header).
pub const MAGIC_AUDIO_V2: [u8; 4] = *b"MDA2";
/// 1000 Hz mouse micro-frame UDP magic (UDP 49530).
pub const MAGIC_KVM_V1: [u8; 4] = *b"MDK1";
/// Phase 6 reserved Window Teleport low-latency frame stream magic (UDP 49530).
pub const MAGIC_VIDEO_TELEPORT_RESERVED: [u8; 4] = *b"MDV1";

/// Maximum TCP frame payload length (1 MiB) + 16-byte AEAD tag.
pub const MAX_MDF3_FRAME_LEN: u32 = 1_048_576 + 16;

/// Frozen v3 heartbeat interval in milliseconds.
pub const HEARTBEAT_V3_MS: u32 = 500;
