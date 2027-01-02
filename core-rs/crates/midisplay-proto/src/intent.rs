//! Frozen Control-Plane intent origin & kind definitions (Closure 1).

use serde::{Deserialize, Serialize};

/// Bitmask extracting `MdIntentOrigin` from `MdIntent.flags`.
pub const MD_INTENT_ORIGIN_MASK: u32 = 0x0000_0003;
/// Flag bit indicating explicit local human confirmation.
pub const MD_INTENT_FLAG_USER_CONFIRMED: u32 = 1u32 << 8;
/// Flag bit indicating dry-run validation without mutating state.
pub const MD_INTENT_FLAG_DRY_RUN: u32 = 1u32 << 9;
/// Flag bit indicating the intent originated from the `midisplay` CLI control plane.
/// Does not alter the low 2-bit `MD_INTENT_ORIGIN_MASK`.
pub const MD_INTENT_FLAG_CLI_ORIGIN: u32 = 1u32 << 10;

/// Origin of a control-plane intent, encoded in the low 2 bits of `MdIntent.flags`.
#[repr(u32)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum MdIntentOrigin {
    #[default]
    LocalUi = 0,
    RemotePeer = 1,
    AiAgent = 2,
    System = 3,
}

impl MdIntentOrigin {
    /// Extracts the intent origin from `MdIntent.flags`.
    #[inline]
    pub const fn from_flags(flags: u32) -> Self {
        match flags & MD_INTENT_ORIGIN_MASK {
            0 => Self::LocalUi,
            1 => Self::RemotePeer,
            2 => Self::AiAgent,
            _ => Self::System,
        }
    }
}

/// Append-only control-plane intent discriminant grouped by subsystem (`0x0000..0x06FF`).
#[repr(u32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum MdIntentKind {
    // 0x0000: Core / Diagnostics / Clock
    NoopPing = 0x0000,
    RequestSnapshot = 0x0001,
    ClockSample = 0x0002,

    // 0x0100: Peer / Net (M1)
    PeerConnect = 0x0100,
    PeerDisconnect = 0x0101,
    PeerPairApprove = 0x0102,
    PeerUnpair = 0x0103,

    // 0x0200: Audio (M7)
    AudioSetSyncGroup = 0x0200,
    AudioSetEndpointGain = 0x0201,
    AudioSetEndpointMute = 0x0202,
    AudioSetCalibratedOffset = 0x0203,

    // 0x0300: KVM (M5)
    KvmSetPoolMode = 0x0300,
    KvmFocusHost = 0x0301,
    KvmSetPollingRate = 0x0302,

    // 0x0400: Clipboard & File Transfer (M6)
    ClipboardSetEnabled = 0x0400,
    FileTransferCancel = 0x0401,

    // 0x0500: Display Topology & DDC (M3/M4)
    DisplayApplyTopology = 0x0500,
    DisplayDdcSetVcp = 0x0501,
    DisplaySetCalibrationActive = 0x0502,

    // 0x0600: AI Agent Gate (Phase 5)
    AgentSetAuthLevel = 0x0600,
    AgentPauseSession = 0x0601,
    AgentResumeSession = 0x0602,
    AgentRevokeSession = 0x0603,
}

impl MdIntentKind {
    /// Decodes a raw `u32` intent kind discriminant.
    #[inline]
    pub const fn from_u32(v: u32) -> Option<Self> {
        match v {
            0x0000 => Some(Self::NoopPing),
            0x0001 => Some(Self::RequestSnapshot),
            0x0002 => Some(Self::ClockSample),
            0x0100 => Some(Self::PeerConnect),
            0x0101 => Some(Self::PeerDisconnect),
            0x0102 => Some(Self::PeerPairApprove),
            0x0103 => Some(Self::PeerUnpair),
            0x0200 => Some(Self::AudioSetSyncGroup),
            0x0201 => Some(Self::AudioSetEndpointGain),
            0x0202 => Some(Self::AudioSetEndpointMute),
            0x0203 => Some(Self::AudioSetCalibratedOffset),
            0x0300 => Some(Self::KvmSetPoolMode),
            0x0301 => Some(Self::KvmFocusHost),
            0x0302 => Some(Self::KvmSetPollingRate),
            0x0400 => Some(Self::ClipboardSetEnabled),
            0x0401 => Some(Self::FileTransferCancel),
            0x0500 => Some(Self::DisplayApplyTopology),
            0x0501 => Some(Self::DisplayDdcSetVcp),
            0x0502 => Some(Self::DisplaySetCalibrationActive),
            0x0600 => Some(Self::AgentSetAuthLevel),
            0x0601 => Some(Self::AgentPauseSession),
            0x0602 => Some(Self::AgentResumeSession),
            0x0603 => Some(Self::AgentRevokeSession),
            _ => None,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn intent_origin_extraction_and_flags() {
        assert_eq!(MdIntentOrigin::from_flags(0), MdIntentOrigin::LocalUi);
        assert_eq!(MdIntentOrigin::from_flags(1), MdIntentOrigin::RemotePeer);
        assert_eq!(
            MdIntentOrigin::from_flags(2 | MD_INTENT_FLAG_USER_CONFIRMED),
            MdIntentOrigin::AiAgent
        );
        assert_eq!(
            MdIntentOrigin::from_flags(3 | MD_INTENT_FLAG_DRY_RUN),
            MdIntentOrigin::System
        );
        assert_eq!(MD_INTENT_ORIGIN_MASK, 0x0000_0003);
        assert_eq!(MD_INTENT_FLAG_CLI_ORIGIN, 1u32 << 10);
        assert_eq!(MD_INTENT_FLAG_CLI_ORIGIN & MD_INTENT_ORIGIN_MASK, 0);
        assert_eq!(
            MdIntentOrigin::from_flags((MdIntentOrigin::LocalUi as u32) | MD_INTENT_FLAG_CLI_ORIGIN),
            MdIntentOrigin::LocalUi
        );
        assert_eq!(
            MdIntentOrigin::from_flags((MdIntentOrigin::AiAgent as u32) | MD_INTENT_FLAG_CLI_ORIGIN),
            MdIntentOrigin::AiAgent
        );
    }

    #[test]
    fn intent_kind_round_trip() {
        assert_eq!(MdIntentKind::from_u32(0x0000), Some(MdIntentKind::NoopPing));
        assert_eq!(
            MdIntentKind::from_u32(0x0203),
            Some(MdIntentKind::AudioSetCalibratedOffset)
        );
        assert_eq!(
            MdIntentKind::from_u32(0x0603),
            Some(MdIntentKind::AgentRevokeSession)
        );
        assert_eq!(MdIntentKind::from_u32(0xFFFF), None);
    }
}
