//! Frozen 64-bit capability bitflags with unknown-bit retention.

use bitflags::bitflags;
use serde::{Deserialize, Deserializer, Serialize, Serializer};

bitflags! {
    /// 64-bit node capability flags (RUST_CORE_SPEC §3.2.1).
    ///
    /// Unknown bits (e.g., future 17..31 or 36..63) are retained transparently
    /// on parse and serialization to preserve forward compatibility.
    #[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
    pub struct CapabilityFlags: u64 {
        /// Bit 0: Capture local physical HID input and suppress local cursor.
        const CAP_INPUT_CAPTURE            = 1u64 << 0;
        /// Bit 1: Inject synthetic HID keyboard/mouse events locally.
        const CAP_INPUT_INJECT             = 1u64 << 1;
        /// Bit 2: Capture/inject across UAC / Winlogon / secure desktop.
        const CAP_INPUT_ELEVATED_DESKTOP   = 1u64 << 2;
        /// Bit 3: Capture local system loopback audio.
        const CAP_SYS_AUDIO_CAPTURE        = 1u64 << 3;
        /// Bit 4: Mute local direct playback while capturing system audio.
        const CAP_SYS_AUDIO_LOCAL_MUTE     = 1u64 << 4;
        /// Bit 5: Render audio to a specific endpoint and report HW latency.
        const CAP_AUDIO_DIRECTED_RENDER    = 1u64 << 5;
        /// Bit 6: Capture microphone with integrated AEC3.
        const CAP_MIC_CAPTURE_AEC          = 1u64 << 6;
        /// Bit 7: Inject into a local virtual microphone bridge.
        const CAP_VIRTUAL_MIC_INJECT       = 1u64 << 7;
        /// Bit 8: Support 48 kHz 5 ms CELT Opus (Phase 1.5+).
        const CAP_AUDIO_CODEC_OPUS         = 1u64 << 8;
        /// Bit 9: Text & PNG clipboard synchronization.
        const CAP_CLIPBOARD_TEXT_IMAGE     = 1u64 << 9;
        /// Bit 10: Pull-based file streaming (BLAKE3 + LZ4).
        const CAP_FILE_PULL_STREAM         = 1u64 << 10;
        /// Bit 11: Four-quadrant cross-screen drag handoff.
        const CAP_CROSS_SCREEN_DRAG        = 1u64 << 11;
        /// Bit 12: Report physical millimeter display topology and warp seams.
        const CAP_DISPLAY_TOPOLOGY_MM      = 1u64 << 12;
        /// Bit 13: Execute DDC/CI VCP relay commands on behalf of peers.
        const CAP_DDC_CI_RELAY             = 1u64 << 13;
        /// Bit 14: Participate in smart monitor BLE/ADB port-host leases.
        const CAP_SMART_MONITOR_LEASE      = 1u64 << 14;
        /// Bit 15: Support MDA2 unified-clock Sync Playout v3.
        const CAP_SYNC_PLAYOUT_V3          = 1u64 << 15;

        /// Bit 16 (Phase 6 reserved): Window Teleport over UDP 49530 `"MDV1"`.
        /// Must remain 0 in Phases 0-5.
        const CAP_WINDOW_TELEPORT_RESERVED = 1u64 << 16;

        /// Bit 32 (Phase 5 reserved): On-demand screen capture for AI Agent.
        const CAP_SCREEN_CAPTURE           = 1u64 << 32;
        /// Bit 33 (Phase 5 reserved): Accessibility / UIA / AT-SPI UI tree query.
        const CAP_UI_TREE                  = 1u64 << 33;
        /// Bit 34 (Phase 5 reserved): Local policy allows remote AiAgent control.
        const CAP_AGENT_CONTROL            = 1u64 << 34;
        /// Bit 35 (Phase 5 reserved): Background virtual display binding for Agent.
        const CAP_VIRTUAL_DISPLAY          = 1u64 << 35;

        // Retain any unknown future bits transparently.
        const _ = !0u64;
    }
}

impl Serialize for CapabilityFlags {
    fn serialize<S: Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        self.bits().serialize(serializer)
    }
}

impl<'de> Deserialize<'de> for CapabilityFlags {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        u64::deserialize(deserializer).map(Self::from_bits_retain)
    }
}

impl CapabilityFlags {
    /// Mask of Phase 5 & Phase 6 reserved bits that must be 0 in Phases 0-4.
    pub const PHASE_5_6_RESERVED_MASK: u64 = Self::CAP_WINDOW_TELEPORT_RESERVED.bits()
        | Self::CAP_SCREEN_CAPTURE.bits()
        | Self::CAP_UI_TREE.bits()
        | Self::CAP_AGENT_CONTROL.bits()
        | Self::CAP_VIRTUAL_DISPLAY.bits();

    /// Constructs flags while preserving unknown future bits verbatim.
    #[inline]
    pub const fn from_wire(raw: u64) -> Self {
        Self::from_bits_retain(raw)
    }

    /// Returns the raw 64-bit wire value, including any unknown bits.
    #[inline]
    pub const fn to_wire(self) -> u64 {
        self.bits()
    }

    /// Strips Phase 5 & Phase 6 reserved bits (used by Phase 0-4 local advertisement).
    #[inline]
    pub const fn without_phase_5_6_reserved(self) -> Self {
        Self::from_bits_retain(self.bits() & !Self::PHASE_5_6_RESERVED_MASK)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn capability_bit_positions_match_spec() {
        assert_eq!(CapabilityFlags::CAP_INPUT_CAPTURE.bits(), 1u64 << 0);
        assert_eq!(CapabilityFlags::CAP_SYNC_PLAYOUT_V3.bits(), 1u64 << 15);
        assert_eq!(
            CapabilityFlags::CAP_WINDOW_TELEPORT_RESERVED.bits(),
            1u64 << 16
        );
        assert_eq!(CapabilityFlags::CAP_SCREEN_CAPTURE.bits(), 1u64 << 32);
        assert_eq!(CapabilityFlags::CAP_UI_TREE.bits(), 1u64 << 33);
        assert_eq!(CapabilityFlags::CAP_AGENT_CONTROL.bits(), 1u64 << 34);
        assert_eq!(CapabilityFlags::CAP_VIRTUAL_DISPLAY.bits(), 1u64 << 35);
    }

    #[test]
    fn unknown_bits_are_preserved_transparently() {
        let unknown_bits = (1u64 << 23) | (1u64 << 55);
        let raw = CapabilityFlags::CAP_SYNC_PLAYOUT_V3.bits() | unknown_bits;
        let parsed = CapabilityFlags::from_wire(raw);
        assert!(parsed.contains(CapabilityFlags::CAP_SYNC_PLAYOUT_V3));
        assert_eq!(parsed.to_wire(), raw);

        // Reserved Phase 5/6 strip does not touch unknown bits or bits 0..15.
        let with_reserved = CapabilityFlags::from_wire(
            raw | CapabilityFlags::CAP_WINDOW_TELEPORT_RESERVED.bits()
                | CapabilityFlags::CAP_AGENT_CONTROL.bits(),
        );
        let cleaned = with_reserved.without_phase_5_6_reserved();
        assert_eq!(cleaned.to_wire(), raw);
        assert!(!cleaned.contains(CapabilityFlags::CAP_WINDOW_TELEPORT_RESERVED));
        assert!(!cleaned.contains(CapabilityFlags::CAP_AGENT_CONTROL));
    }
}
