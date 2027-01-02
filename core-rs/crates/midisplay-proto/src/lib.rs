#![forbid(unsafe_code)]

//! MiDisplay wire protocol definitions, capability flags, host identities,
//! Phase 5/6 reserved slots, and frozen control-plane intent enums.

pub mod capabilities;
pub mod constants;
pub mod identity;
pub mod intent;
pub mod wire;

pub use capabilities::CapabilityFlags;
pub use constants::*;
pub use identity::{
    ActorId, ActorKind, AgentAuthLevel, AgentSessionState, HostId, HostShortId,
    MonitorLeaseHostId, PeerHostId, ProtoError,
};
pub use intent::{
    MdIntentKind, MdIntentOrigin, MD_INTENT_FLAG_CLI_ORIGIN, MD_INTENT_FLAG_DRY_RUN,
    MD_INTENT_FLAG_USER_CONFIRMED, MD_INTENT_ORIGIN_MASK,
};
pub use wire::{Mda2FrameHeader, Mdf3FrameHeader, NodeCapabilityDescriptor};
