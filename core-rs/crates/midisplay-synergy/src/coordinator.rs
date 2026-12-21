//! High-level M6 coordinator combining `ClipboardFsm`, `DragCoordinator`,
//! `FileTransferEngine` (`4 send + 4 recv = 8` slots), `TransferProtocolMode` negotiation,
//! and snapshot summary export.

use crate::clipboard::{
    ClipboardFsm, ClipboardRemoteAction, DragCoordinator, HostOsKind,
};
use crate::codec::{negotiate_protocol_mode, TransferProtocolMode};
use crate::file_engine::{FileTransferEngine, M6TransferSummary};
use midisplay_proto::CapabilityFlags;
use serde::{Deserialize, Serialize};

/// Snapshot summary of M6 clipboard & multi-stream file engine state for runtime export.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct M6SnapshotSummary {
    pub clipboard_sync_enabled: bool,
    pub remote_file_armed: bool,
    pub remote_file_item_count: u32,
    pub remote_file_known_bytes: u64,
    pub active_transfers: Vec<M6TransferSummary>,
}

/// High-level M6 coordinator owning the loop-free clipboard FSM, physically isolated
/// 4-quadrant drag coordinator, and 8-slot multi-stream file transfer engine.
#[derive(Clone, Debug)]
pub struct SynergyM6Coordinator {
    local_os: HostOsKind,
    transfer_engine_v3_enabled: bool,
    clipboard: ClipboardFsm,
    drag: DragCoordinator,
    file_engine: FileTransferEngine,
}

impl SynergyM6Coordinator {
    /// Constructs a new `SynergyM6Coordinator`.
    pub fn new(
        local_host_id: impl Into<String>,
        local_os: HostOsKind,
        transfer_engine_v3_enabled: bool,
    ) -> Self {
        Self {
            local_os,
            transfer_engine_v3_enabled,
            clipboard: ClipboardFsm::new(local_host_id),
            drag: DragCoordinator::new(),
            file_engine: FileTransferEngine::new(),
        }
    }

    #[inline]
    pub fn local_os(&self) -> HostOsKind {
        self.local_os
    }

    #[inline]
    pub fn transfer_engine_v3_enabled(&self) -> bool {
        self.transfer_engine_v3_enabled
    }

    /// Toggles the `TransferEngineV3` feature flag for instant grayscale fallback.
    #[inline]
    pub fn set_transfer_engine_v3_enabled(&mut self, enabled: bool) {
        self.transfer_engine_v3_enabled = enabled;
    }

    /// Negotiates `V3` (BLAKE3 + adaptive LZ4) vs `V2Legacy` (SHA-256 + raw) with a peer.
    #[inline]
    pub fn negotiate_peer_mode(&self, peer_caps: CapabilityFlags) -> TransferProtocolMode {
        negotiate_protocol_mode(self.transfer_engine_v3_enabled, peer_caps)
    }

    /// Enables or disables clipboard synchronization (disabling clears any armed remote
    /// file index without triggering a file pull).
    pub fn set_clipboard_sync_enabled(&mut self, enabled: bool) -> Option<ClipboardRemoteAction> {
        self.clipboard.set_enabled(enabled)
    }

    #[inline]
    pub fn clipboard(&self) -> &ClipboardFsm {
        &self.clipboard
    }

    #[inline]
    pub fn clipboard_mut(&mut self) -> &mut ClipboardFsm {
        &mut self.clipboard
    }

    #[inline]
    pub fn drag(&self) -> &DragCoordinator {
        &self.drag
    }

    #[inline]
    pub fn drag_mut(&mut self) -> &mut DragCoordinator {
        &mut self.drag
    }

    #[inline]
    pub fn file_engine(&self) -> &FileTransferEngine {
        &self.file_engine
    }

    #[inline]
    pub fn file_engine_mut(&mut self) -> &mut FileTransferEngine {
        &mut self.file_engine
    }

    /// Exports an immutable snapshot summary matching `CoreStateSnapshot` M6 fields.
    pub fn snapshot_summary(&self) -> M6SnapshotSummary {
        let (remote_file_armed, remote_file_item_count, remote_file_known_bytes) =
            match self.clipboard.armed_remote_file_index() {
                Some(idx) => (true, idx.item_count, idx.total_known_bytes),
                None => (false, 0, 0),
            };
        M6SnapshotSummary {
            clipboard_sync_enabled: self.clipboard.is_enabled(),
            remote_file_armed,
            remote_file_item_count,
            remote_file_known_bytes,
            active_transfers: self.file_engine.active_transfer_summaries(),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::clipboard::{FileIndexItem, RemoteFileIndexPayload, FILE_TOKEN_TTL_US};
    use crate::file_engine::{FileReceiverSession, FileSenderSession, SenderFileEntry};

    #[test]
    fn coordinator_exports_snapshot_summary_and_negotiates_v3_v2() {
        let mut coord = SynergyM6Coordinator::new("host-mac", HostOsKind::MacOs, true);

        assert_eq!(
            coord.negotiate_peer_mode(CapabilityFlags::CAP_FILE_PULL_STREAM),
            TransferProtocolMode::V3
        );
        coord.set_transfer_engine_v3_enabled(false);
        assert_eq!(
            coord.negotiate_peer_mode(CapabilityFlags::CAP_FILE_PULL_STREAM),
            TransferProtocolMode::V2Legacy
        );
        coord.set_transfer_engine_v3_enabled(true);

        // Arm remote file index
        let _ = coord.clipboard_mut().on_remote_file_index(
            RemoteFileIndexPayload {
                origin_host_id: "host-win".to_owned(),
                logical_clock: 2,
                token_hex: "c".repeat(64),
                item_count: 3,
                total_known_bytes: 12_345,
                items: vec![FileIndexItem {
                    name: "a.txt".to_owned(),
                    size_bytes: Some(12_345),
                    is_dir: false,
                }],
                issued_mono_us: 100,
                expires_mono_us: 100 + FILE_TOKEN_TTL_US,
            },
            200,
        );

        // Open 1 send + 1 recv transfer
        coord
            .file_engine_mut()
            .open_send_session(FileSenderSession::new(
                10,
                1,
                TransferProtocolMode::V3,
                vec![SenderFileEntry {
                    entry_id: 1,
                    rel_path: "out.bin".to_owned(),
                    size_bytes: 8192,
                }],
                4096,
                200,
            ))
            .unwrap();
        coord
            .file_engine_mut()
            .open_recv_session(FileReceiverSession::new(
                20,
                TransferProtocolMode::V2Legacy,
                2,
                16_384,
                HostOsKind::MacOs,
                200,
            ))
            .unwrap();

        let snap = coord.snapshot_summary();
        assert!(snap.clipboard_sync_enabled);
        assert!(snap.remote_file_armed);
        assert_eq!(snap.remote_file_item_count, 3);
        assert_eq!(snap.remote_file_known_bytes, 12_345);
        assert_eq!(snap.active_transfers.len(), 2);

        // Disabling clipboard clears armed index without pulling
        let act = coord.set_clipboard_sync_enabled(false).expect("cleared");
        assert!(!act.triggers_file_receive());
        let snap2 = coord.snapshot_summary();
        assert!(!snap2.clipboard_sync_enabled);
        assert!(!snap2.remote_file_armed);
        assert_eq!(snap2.remote_file_item_count, 0);
        assert_eq!(snap2.remote_file_known_bytes, 0);
    }
}
