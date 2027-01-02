//! MiDisplay unified control-plane storage, canonical JSON-RPC 2.0 protocol,
//! dual-channel local IPC transport, and legacy config migration engine.
//!
//! Safety invariant:
//! - Crate-wide `unsafe_code = "deny"` (inherited from workspace lints).
//! - ONLY [`ipc_os`] carries targeted `#[allow(unsafe_code)]` with per-block `// SAFETY:` proofs.
//! - Zero `tokio` / `async-std` / `openssl` / `ring` dependencies (obeys `dag_guard.rs`).

pub mod client;
pub mod ipc_os;
pub mod migration;
pub mod paths;
pub mod protocol;
pub mod schema;
pub mod server;
pub mod storage;
pub mod toml_store;

pub use client::{ControlClient, ControlClientError};
pub use migration::{migrate_legacy_snapshot, LegacySource, MigrationReport};
pub use paths::StoragePaths;
pub use protocol::{
    resolve_target, ActorRole, CallerContext, ErrorCode, EventEnvelope, IpcChannelKind,
    ResolvedTarget, ResourceIdKind, RpcError, RpcErrorData, RpcId, RpcNotification, RpcRequest,
    RpcResponse, SelectorContext, TargetCandidate, MAX_FRAME_BYTES, PROTOCOL_VERSION,
};
pub use schema::{
    AudioConfig, AudioRouterViewMode, BrightnessBackend, ClipboardConfig, ConfigV1,
    ConfigValidationError, DaemonConfig, DdcPortConfig, DisplaysConfig, EngineOverridesConfig,
    ExternalDisplayConfig, HotkeysConfig, InputHotkeysConfig, KvmConfig, LayoutConfig,
    MigrationMarker, PeerConfig, PeerIdentitySecrets, PeerRuntimeState, PortHostBinding,
    RecoveryWalState, SecretsSummary, SecretsV1, SmartMonitorAdbConfig, SmartMonitorBleConfig,
    SmartMonitorConfig, StartupMode, StateV1, UiAppearance, UiConfig, UiPanelConfig, UiTheme,
    VolumeRoutingMode, WorkspaceState,
};
pub use server::{ControlServer, EngineInfo, RpcDispatchFn};
pub use storage::{ConfigChangeEvent, ConfigReloadCallback, FileFingerprint, StorageManager};
pub use toml_store::{
    apply_set_entries, apply_unset_keys, config_to_toml_preserving, get_value_by_path,
    parse_and_validate_toml, DEFAULT_CONFIG_TOML,
};
