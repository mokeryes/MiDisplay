//! Thin macOS umbrella staticlib combining `midisplay-ffi-c` (`core-rs`) and
//! `midisplay-gpui-probe` (`ui-gpui`) into a single `libmidisplay_mac.a` so the
//! Swift host links against one Rust std/unwind runtime with zero duplicate
//! symbols.

pub extern crate midisplay_core;
pub extern crate midisplay_gpui;

use core::ffi::{c_float, c_int, c_void};

#[repr(transparent)]
struct SymbolAnchor(*const ());

// SAFETY: Every entry is a static function address with process lifetime.
unsafe impl Sync for SymbolAnchor {}

unsafe extern "C" {
    // `midisplay-gpui-probe` private module C ABI export
    fn md_live_snapshot(data: *const u8, len: usize) -> bool;

    // `bundled-aec3` C++ exports exposed to the macOS Swift host
    #[cfg(feature = "bundled-aec3")]
    fn md_aec3_create(
        sample_rate_hz: c_int,
        render_channels: c_int,
        capture_channels: c_int,
    ) -> *mut c_void;
    #[cfg(feature = "bundled-aec3")]
    fn md_aec3_destroy(handle: *mut c_void);
    #[cfg(feature = "bundled-aec3")]
    fn md_aec3_reset(handle: *mut c_void);
    #[cfg(feature = "bundled-aec3")]
    fn md_aec3_set_stream_delay_ms(handle: *mut c_void, delay_ms: c_int);
    #[cfg(feature = "bundled-aec3")]
    fn md_aec3_analyze_render(handle: *mut c_void, render_10ms: *const c_float);
    #[cfg(feature = "bundled-aec3")]
    fn md_aec3_process_capture(handle: *mut c_void, capture_10ms: *mut c_float, is_saturated: c_int);
    #[cfg(feature = "bundled-aec3")]
    fn md_aec3_get_metrics(
        handle: *const c_void,
        out_delay_ms: *mut c_int,
        out_erle_db: *mut c_float,
    );
}

/// Strong symbol retention table anchoring all 119 externally visible C ABI
/// symbols (87 core + 21 `md_control_*` in `midisplay-ffi-c` + 7 `bundled-aec3`
/// + 4 `midisplay-gpui-probe`) against ThinLTO / `ar` / `-dead_strip` pruning.
#[used]
static KEEP_MAC_FFI_SYMBOLS: &[SymbolAnchor] = &[
    // --- midisplay-ffi-c: Lifecycle & snapshots (8) ---
    SymbolAnchor(midisplay_core::md_core_abi_version as *const ()),
    SymbolAnchor(midisplay_core::md_core_create as *const ()),
    SymbolAnchor(midisplay_core::md_core_shutdown as *const ()),
    SymbolAnchor(midisplay_core::md_core_destroy as *const ()),
    SymbolAnchor(midisplay_core::md_core_read_snapshot_pod as *const ()),
    SymbolAnchor(midisplay_core::md_core_read_snapshot_json as *const ()),
    SymbolAnchor(midisplay_core::md_core_free_slice as *const ()),
    SymbolAnchor(midisplay_core::md_core_dispatch_intent as *const ()),
    // --- midisplay-ffi-c: Audio RT, calibration & codecs (22) ---
    SymbolAnchor(midisplay_core::md_audio_register_local_endpoint as *const ()),
    SymbolAnchor(midisplay_core::md_audio_update_endpoint_latency as *const ()),
    SymbolAnchor(midisplay_core::md_audio_push_sys_capture_f32 as *const ()),
    SymbolAnchor(midisplay_core::md_audio_push_mic_capture_f32 as *const ()),
    SymbolAnchor(midisplay_core::md_audio_render_mix_f32 as *const ()),
    SymbolAnchor(midisplay_core::md_audio_set_endpoint_user_offset_us as *const ()),
    SymbolAnchor(midisplay_core::md_audio_set_route_gain as *const ()),
    SymbolAnchor(midisplay_core::md_audio_set_sync_group as *const ()),
    SymbolAnchor(midisplay_core::md_audio_pump_local_capture as *const ()),
    SymbolAnchor(midisplay_core::md_audio_ingest_remote_packet as *const ()),
    SymbolAnchor(midisplay_core::md_audio_start_chirp_calibration as *const ()),
    SymbolAnchor(midisplay_core::md_audio_feed_calibration_capture as *const ()),
    SymbolAnchor(midisplay_core::md_audio_poll_calibration_result as *const ()),
    SymbolAnchor(midisplay_core::md_audio_bundled_aec3_enabled as *const ()),
    SymbolAnchor(midisplay_core::md_audio_bundled_opus_enabled as *const ()),
    SymbolAnchor(midisplay_core::md_audio_set_opus_fallback_enabled as *const ()),
    SymbolAnchor(midisplay_core::md_audio_report_peer_net_feedback as *const ()),
    SymbolAnchor(midisplay_core::md_audio_pump_local_capture_packets as *const ()),
    SymbolAnchor(midisplay_core::md_audio_pump_local_capture_fanout as *const ()),
    SymbolAnchor(midisplay_core::md_audio_pump_local_capture_packets_fanout as *const ()),
    SymbolAnchor(midisplay_core::md_clock_now_unified_us as *const ()),
    SymbolAnchor(midisplay_core::md_clock_feed_probe as *const ()),
    // --- midisplay-ffi-c: Clock probe & legacy MDA1 auth (2) ---
    SymbolAnchor(midisplay_core::md_clock_encode_mdc1_probe as *const ()),
    SymbolAnchor(midisplay_core::md_crypto_compute_mda1_tag64 as *const ()),
    // --- midisplay-ffi-c: Phase 3.5 media crypto & clock channel (9) ---
    SymbolAnchor(midisplay_core::md_media_next_sequence as *const ()),
    SymbolAnchor(midisplay_core::md_media_public_key as *const ()),
    SymbolAnchor(midisplay_core::md_media_create as *const ()),
    SymbolAnchor(midisplay_core::md_media_destroy as *const ()),
    SymbolAnchor(midisplay_core::md_media_packet as *const ()),
    SymbolAnchor(midisplay_core::md_media_clock_create as *const ()),
    SymbolAnchor(midisplay_core::md_media_clock_destroy as *const ()),
    SymbolAnchor(midisplay_core::md_media_receive as *const ()),
    SymbolAnchor(midisplay_core::md_media_make_probe as *const ()),
    // --- midisplay-ffi-c: Clipboard, drag, DRR, path safety & file chunks (21) ---
    SymbolAnchor(midisplay_core::md_transfer_set_v3_enabled as *const ()),
    SymbolAnchor(midisplay_core::md_transfer_is_v3_enabled as *const ()),
    SymbolAnchor(midisplay_core::md_transfer_negotiate_protocol as *const ()),
    SymbolAnchor(midisplay_core::md_clipboard_observe_local_json as *const ()),
    SymbolAnchor(midisplay_core::md_clipboard_ingest_remote_json as *const ()),
    SymbolAnchor(midisplay_core::md_clipboard_clear_remote_file_index as *const ()),
    SymbolAnchor(midisplay_core::md_clipboard_validate_file_token as *const ()),
    SymbolAnchor(midisplay_core::md_drag_authorize_outbound_json as *const ()),
    SymbolAnchor(midisplay_core::md_drag_validate_and_consume_token as *const ()),
    SymbolAnchor(midisplay_core::md_drag_revoke as *const ()),
    SymbolAnchor(midisplay_core::md_transfer_upsert_summary as *const ()),
    SymbolAnchor(midisplay_core::md_transfer_remove_summary as *const ()),
    SymbolAnchor(midisplay_core::md_transfer_drr_enqueue as *const ()),
    SymbolAnchor(midisplay_core::md_transfer_drr_dequeue as *const ()),
    SymbolAnchor(midisplay_core::md_transfer_drr_cancel_flow as *const ()),
    SymbolAnchor(midisplay_core::md_path_sanitize_relative as *const ()),
    SymbolAnchor(midisplay_core::md_path_commit_staging_no_overwrite as *const ()),
    SymbolAnchor(midisplay_core::md_file_chunk_v3 as *const ()),
    SymbolAnchor(midisplay_core::md_transfer_step as *const ()),
    SymbolAnchor(midisplay_core::md_transfer_validate_end as *const ()),
    SymbolAnchor(midisplay_core::md_transfer_accept_chunk as *const ()),
    // --- midisplay-ffi-c: Symmetric KVM, DisplaySync & AgentGate (25) ---
    SymbolAnchor(midisplay_core::md_kvm_on_local_hid_event as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_pop_inject_batch as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_set_engine_v3_enabled as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_register_peer as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_unregister_peer as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_update_peer_rtt as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_ingest_remote_batch as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_ingest_mdk1 as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_tick as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_hid_map_lookup_json as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_decode_v2 as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_precedence as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_effective_time as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_idle as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_lease as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_race_us as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_hold_us as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_source_active as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_ready as *const ()),
    SymbolAnchor(midisplay_core::md_kvm_key as *const ()),
    SymbolAnchor(midisplay_core::md_display_command_json as *const ()),
    SymbolAnchor(midisplay_core::md_agent_notify_sensitive_boundary as *const ()),
    SymbolAnchor(midisplay_core::md_agent_submit_input as *const ()),
    SymbolAnchor(midisplay_core::md_agent_export_audit_jsonl as *const ()),
    SymbolAnchor(midisplay_core::md_agent_verify_audit_jsonl as *const ()),
    // --- midisplay-ffi-c: Control-plane IPC, 3-tier storage & migration (21) ---
    SymbolAnchor(midisplay_core::md_control_alloc_slice as *const ()),
    SymbolAnchor(midisplay_core::md_control_create as *const ()),
    SymbolAnchor(midisplay_core::md_control_destroy as *const ()),
    SymbolAnchor(midisplay_core::md_control_start_ipc as *const ()),
    SymbolAnchor(midisplay_core::md_control_stop_ipc as *const ()),
    SymbolAnchor(midisplay_core::md_control_get_paths_json as *const ()),
    SymbolAnchor(midisplay_core::md_control_broadcast_event as *const ()),
    SymbolAnchor(midisplay_core::md_control_config_get_json as *const ()),
    SymbolAnchor(midisplay_core::md_control_config_set_json as *const ()),
    SymbolAnchor(midisplay_core::md_control_config_unset_json as *const ()),
    SymbolAnchor(midisplay_core::md_control_config_validate_toml as *const ()),
    SymbolAnchor(midisplay_core::md_control_config_reload as *const ()),
    SymbolAnchor(midisplay_core::md_control_config_flush as *const ()),
    SymbolAnchor(midisplay_core::md_control_config_migrate_legacy_json as *const ()),
    SymbolAnchor(midisplay_core::md_control_state_get_json as *const ()),
    SymbolAnchor(midisplay_core::md_control_state_merge_json as *const ()),
    SymbolAnchor(midisplay_core::md_control_secrets_get_ble_token as *const ()),
    SymbolAnchor(midisplay_core::md_control_secrets_set_ble_token as *const ()),
    SymbolAnchor(midisplay_core::md_control_secrets_get_peer_identity_json as *const ()),
    SymbolAnchor(midisplay_core::md_control_secrets_set_peer_identity_json as *const ()),
    SymbolAnchor(midisplay_core::md_control_resolve_target_json as *const ()),
    // --- bundled-aec3 (7) ---
    #[cfg(feature = "bundled-aec3")]
    SymbolAnchor(md_aec3_create as *const ()),
    #[cfg(feature = "bundled-aec3")]
    SymbolAnchor(md_aec3_destroy as *const ()),
    #[cfg(feature = "bundled-aec3")]
    SymbolAnchor(md_aec3_reset as *const ()),
    #[cfg(feature = "bundled-aec3")]
    SymbolAnchor(md_aec3_set_stream_delay_ms as *const ()),
    #[cfg(feature = "bundled-aec3")]
    SymbolAnchor(md_aec3_analyze_render as *const ()),
    #[cfg(feature = "bundled-aec3")]
    SymbolAnchor(md_aec3_process_capture as *const ()),
    #[cfg(feature = "bundled-aec3")]
    SymbolAnchor(md_aec3_get_metrics as *const ()),
    // --- midisplay-gpui-probe (4) ---
    SymbolAnchor(midisplay_gpui::md_run as *const ()),
    SymbolAnchor(midisplay_gpui::md_request as *const ()),
    SymbolAnchor(md_live_snapshot as *const ()),
    SymbolAnchor(midisplay_gpui::md_name as *const ()),
];

#[cfg(test)]
mod tests {
    use super::KEEP_MAC_FFI_SYMBOLS;

    #[test]
    fn anchors_all_119_mac_ffi_symbols_non_null() {
        let expected = if cfg!(feature = "bundled-aec3") { 119 } else { 112 };
        assert_eq!(
            KEEP_MAC_FFI_SYMBOLS.len(),
            expected,
            "KEEP_MAC_FFI_SYMBOLS count drifted"
        );
        for (idx, anchor) in KEEP_MAC_FFI_SYMBOLS.iter().enumerate() {
            assert!(
                !anchor.0.is_null(),
                "FFI symbol anchor at index {idx} resolved to null"
            );
        }
    }
}
