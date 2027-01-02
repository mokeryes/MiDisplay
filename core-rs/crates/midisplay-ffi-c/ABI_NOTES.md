# MiDisplay Core C99 ABI Notes (`MD_CORE_ABI_VERSION = 0x00010000`)

This document records the three frozen Phase 0 ABI closures enforced by `core-rs/crates/midisplay-ffi-c`, `core-rs/include/midisplay_core.h`, and `core-rs/crates/midisplay-sim`.

## 1. Closure 1 — Control-Plane Intent Origin & Kind (`MdIntentOrigin`, `MdIntentKind`)

- `MdIntent.flags` encodes `MdIntentOrigin` in bits `0..1` (`MD_INTENT_ORIGIN_MASK = 0x00000003`):
  - `MD_INTENT_ORIGIN_LOCAL_UI = 0`
  - `MD_INTENT_ORIGIN_REMOTE_PEER = 1`
  - `MD_INTENT_ORIGIN_AI_AGENT = 2`
  - `MD_INTENT_ORIGIN_SYSTEM = 3`
- Bit flags:
  - `MD_INTENT_FLAG_USER_CONFIRMED = 1 << 8` (`0x0100`)
  - `MD_INTENT_FLAG_DRY_RUN = 1 << 9` (`0x0200`)
- `MdIntentKind` is append-only and partitioned by subsystem (`0x0000` Core/Clock, `0x0100` Peer/Net, `0x0200` Audio, `0x0300` KVM, `0x0400` Clipboard/File, `0x0500` Display/DDC, `0x0600` AI Agent Gate). Existing discriminants are never renumbered.
- Zero-trust gate:
  - Intents with `MD_INTENT_ORIGIN_AI_AGENT` are immediately rejected with `MD_ERR_PERMISSION_DENIED` while `AgentAuthLevel == Off`.
  - Only `MD_INTENT_ORIGIN_LOCAL_UI` or `MD_INTENT_ORIGIN_SYSTEM` may invoke `MD_INTENT_AGENT_SET_AUTH_LEVEL`.

## 2. Closure 2 — Deterministic JSON Snapshot Schema v1

`md_core_read_snapshot_json(handle, since_gen, out_utf8)` returns:
- `{ ptr = NULL, len = 0, cap = 0 }` with `MD_OK` when `since_gen != 0 && since_gen == current_generation`.
- Otherwise a Rust-allocated UTF-8 JSON object (must be freed via `md_core_free_slice`) with frozen Schema v1 fields:
  - `schema_version`: `1`
  - `generation`: monotonically increasing `u64` (starts at `1`)
  - `abi_version`: `0x00010000` (`65536`)
  - `host_id`, `host_name`, `os_tag`, `capability_flags`
  - `clock`: `ClockSnapshot` (`epoch_id`, `leader_short_id`, `flags`, `uncertainty_us`, `local_ref_us`, `unified_ref_us`, `skew_ppb`, `generation`)
  - `peers`: array of peer summaries
  - `audio`: `{ sync_group_active, worst_sync_err_us, calibrated_offset_us, endpoints }`
  - `kvm`: `{ pool_mode, polling_rate_hz, active_focus_host_id }`
  - `transfers`: array of active transfer summaries
  - `active_agent_session`: `{ state, auth_level, action_count, last_action_mono_us, agent_name, target_host_id, target_display_key }`

## 3. Closure 3 — Frozen POD Layout, `cbindgen` Drift Guard & `ffi_guard!`

- Compile-time Rust `const` assertions AND C11 `_Static_assert` / C++17 `static_assert` in `midisplay_core.h` lock the exact struct sizes:
  - `MdLocalHidEvent`: `32` bytes (align 8)
  - `MdInjectEvent`: `32` bytes (align 8)
  - `MdRenderResult`: `12` bytes (align 4)
  - `MdActiveAgentSessionSummary`: `152` bytes (align 8)
  - `MdCoreSnapshotHeader`: `32` bytes (align 8)
  - `MdCoreSnapshotPod`: `240` bytes (align 8)
- `MD_ABI_VERSION` is provided as a `#define` compatibility alias for `MD_CORE_ABI_VERSION`.
- Header generation runs inside `midisplay-ffi-c/build.rs` writing exclusively to `$OUT_DIR/midisplay_core.h` during normal builds (preventing parallel `arm64`/`x86_64` source-tree write races). Regenerate the committed header deliberately via `MIDISPLAY_UPDATE_HEADER=1 cargo check -p midisplay-ffi-c`. Unit test `committed_header_has_zero_drift_against_out_dir` enforces byte-for-byte parity.
- Panic firewall (`ffi_guard!`): every `extern "C"` function executes inside `std::panic::catch_unwind(AssertUnwindSafe(...))` with `panic = "unwind"` in `[profile.release]`. Any caught panic logs via `on_log` and returns `MD_ERR_INTERNAL_PANIC` (or `MD_HOOK_PASS_THROUGH` / zero-frame silence on RT data-plane hot paths).
- Ownership: caller never frees `MdByteSlice` with C `free()`; always pass back to `md_core_free_slice` (empty slice is a safe no-op).
- MSRV note: Workspace declares `rust-version = "1.81"` as the floor; verified on local `rustc 1.94.0` with `rust-toolchain.toml` tracking `channel = "stable"`.

## 4. Phase 1 Additive Exports (ABI-compatible; `MD_CORE_ABI_VERSION` stays `0x00010000`)

All Phase 0 symbols and POD sizes are unchanged; Phase 1 only **adds** functions (every one wrapped in `ffi_guard!`):

| Symbol | Thread contract |
| --- | --- |
| `md_audio_push_sys_capture_f32` / `md_audio_push_mic_capture_f32` | **RT** (host capture thread, single producer per ring). Anchors carry the real unified capture time via `ClockReader`. |
| `md_audio_render_mix_f32` | **RT** (DAC callback). Drives the lock-free `RtRenderState`; silence while no audio. |
| `md_audio_register_local_endpoint` | Control. Idempotent per slot (stable ring/context pointers); mismatching re-registration is `MD_ERR_INVALID_ARG`. |
| `md_audio_set_endpoint_user_offset_us`, `md_audio_set_route_gain`, `md_audio_set_sync_group` | Control. Pure atomics towards RT. |
| `md_audio_pump_local_capture` | Pump thread (non-RT). Emits plaintext `MDA2` datagrams (seal with `MediaAead` before sending) and feeds the local synchronous render ring. `local_render_slot >= MD_MAX_AUDIO_ENDPOINTS` disables the local feed. |
| `md_audio_ingest_remote_packet` | Net thread (non-RT). Expects an already authenticated/decrypted `MDA2` / `MDA1` datagram. |
| `md_audio_start_chirp_calibration`, `md_audio_feed_calibration_capture`, `md_audio_poll_calibration_result` | Control. Poll returns `1` done / `0` in progress / `-1` error. |
| `md_clock_now_unified_us`, `md_clock_feed_probe`, `md_clock_encode_mdc1_probe` | Any thread. `seq` of the MDC1 encoder is the destination peer `HostShortId` bound into the `Tag64` (the datagram has no sequence field). |
| `md_crypto_compute_mda1_tag64` | Any thread. |
| `md_audio_bundled_aec3_enabled` | Any thread; also anchors `Aec3Processor` so `md_aec3_*` survive static-library linking. |

## 5. Phase 1.5 Additive Exports (ABI-compatible; `MD_CORE_ABI_VERSION` stays `0x00010000`)

All Phase 0 / Phase 1 symbols and POD layouts remain frozen; Phase 1.5 adds adaptive 5 ms CELT Opus controls (all wrapped in `ffi_guard!`):

| Symbol | Thread contract |
| --- | --- |
| `md_audio_bundled_opus_enabled` | Any thread; also anchors `OpusCeltEncoder` / `OpusCeltDecoder` so `md_opus_*` survive static-library linking. |
| `md_audio_set_opus_fallback_enabled` | Control. Toggles adaptive Opus fallback, syncs active TX selectors, and dynamically sets/clears `CAP_AUDIO_CODEC_OPUS` (Bit 8). |
| `md_audio_report_peer_net_feedback` | Control/Net. Feeds peer Opus capability, `loss_permille` (`30` = `3.0%`), and `jitter_us` into `AdaptiveCodecSelector`; updates `L_cap,m` with the 2.5 ms Opus algorithmic lookahead when active. |
| `md_audio_pump_local_capture_packets` | Pump thread (non-RT). Multi-datagram batching counterpart to `md_audio_pump_local_capture`, returning per-datagram byte lengths in `out_packet_lens` for variable-length Opus and `Opus -> PCM16LE` bridge transitions. |
| `md_audio_pump_local_capture_fanout`, `md_audio_pump_local_capture_packets_fanout` | Pump thread (non-RT). Multi-output local fan-out variants using a 16-bit `local_render_slot_mask` to feed multiple local `LocalSyncDelayLine`s directly with a shared acoustic target (`max(L_hw_i) + margin` in Solo or `D_group` in SyncGroup) without network self-echo rejection. |

### RT iron rules (audited surface)

`md_audio_push_*` and `md_audio_render_mix_f32` perform no `Mutex`/`RwLock`, no heap allocation, no syscalls and no log callbacks.
The only `unsafe` shared state is `rt::RtEndpointSlot` (`UnsafeCell` + `ready` publication flag + `busy` CAS re-entrancy flag);
re-entrant or concurrent render calls on the same slot output silence instead of aliasing `&mut`.
Known one-time cost: the first `ClockReader::snapshot()` on a thread registers that thread's `arc-swap` debt node (a small allocation, lock-free).

## 6. Phase 3 Additive Exports (ABI-compatible; `MD_CORE_ABI_VERSION` stays `0x00010000`)

All frozen Phase 0–2 symbols and POD layouts remain strictly unchanged (`MdLocalHidEvent=32B`, `MdInjectEvent=32B`, `MdRenderResult=12B`, `MdActiveAgentSessionSummary=152B`, `MdCoreSnapshotHeader=32B`, `MdCoreSnapshotPod=240B`). Phase 3 wires `md_kvm_on_local_hid_event` and `md_kvm_pop_inject_batch` to the real M5 `SymmetricKvmEngine` + Phase 5 `AgentGate` and adds the following append-only C99 exports (every one wrapped in `ffi_guard!`, using `uint8_t` for boolean flags to preserve strict `<stddef.h>`/`<stdint.h>` C99 header compatibility):

| Symbol | Thread contract |
| --- | --- |
| `md_kvm_on_local_hid_event`, `md_kvm_pop_inject_batch` | 1000 Hz KVM hot path (`"MIDS"` loopback immunity, `3xEsc` reclaim, `< 1 ms` human preemption, zero-alloc stack pop). Fires `on_inject_ready` whenever synthetic events become ready. |
| `md_kvm_set_engine_v3_enabled`, `md_kvm_register_peer`, `md_kvm_unregister_peer`, `md_kvm_update_peer_rtt` | Control/Net. Manages peer registry, adaptive `1000/500/250 Hz` polling, and disconnect key-up sweeps. |
| `md_kvm_ingest_remote_batch`, `md_kvm_ingest_mdk1`, `md_kvm_tick` | Net/Timer. Decodes `0x32` batches & 34B `"MDK1"` mouse micro-frames, runs 1500 ms anti-stuck-key watchdog and 5000 ms AI Agent lease TTL expiry. |
| `md_kvm_hid_map_lookup_json` | Any thread. `O(1)` 4-OS USB HID Page `0x07` keymap lookup (`hid`, `macos`, `windows_vk`, `windows_scancode`, `linux_evdev`, `ohos`). |
| `md_display_command_json` | Control. Multiplexed JSON command surface for M3/M4 `DisplaySyncCoordinator` (`apply_topology`, `query_topology`, `local_seam_warp`, `edge_glow`, `calibration`, `port_host_eval`, `port_host_codec`, `off_host_eval`, `ddc_relay`, `summary`); invokes `MdShellVTable.ddc_execute` when wired. |
| `md_agent_notify_sensitive_boundary`, `md_agent_submit_input`, `md_agent_export_audit_jsonl`, `md_agent_verify_audit_jsonl` | Control/Agent. Phase 5 zero-overhead AI Agent safety gate, sensitive boundary auto-suspend (`AwaitingConfirm` + Agent-only sweep), and Keyed-BLAKE3 hash-chained audit export/verification. |


## Phase 3.5 native adapters

These additions leave the existing POD layouts and exported signatures unchanged. The app and its static archive must be rebuilt together.

* The system audio capability is `mda2-aead-v1:<64 hex digits>`. The suffix carries the process X25519 public key obtained from `md_media_public_key`. A plain `mda2` offer does not select this transport. The 16-byte legacy hello values are directional HKDF salts. The control channel remains responsible for authenticating peer identity and capabilities.
* Create one `md_media_create` handle per peer and key pair. Preserve it across duplicate hellos and route updates. Retain it for all outstanding operations before calling `md_media_destroy`. A null handle cannot process secure audio.
* The pump returns **plaintext**. Use the individual lengths from `md_audio_pump_local_capture_packets_fanout`. Call `md_media_next_sequence` once per system packet before fanout. A zero return stops transmission. Seal a separate copy per peer with `md_media_packet` and that sequence. Open with sequence zero on receipt, once before render fanout. Drop all failures. Keep MDA1 microphone traffic separate.
* The 0x25 request and 0x26 manifest must both select `fileChunkVersion=3` for a transfer. `md_file_chunk_v3` consumes or returns a native 0x28 frame with the entry ID. Its wire format is a big-endian u32 entry ID, big-endian u32 uncompressed length, u8 compression flags, 32-byte BLAKE3 digest of the original data, then raw or size-prefixed LZ4 bytes. The raw chunk limit is 256 KiB. The whole-file SHA-256 check remains active. Never retry invalid v3 chunks as raw data.
* `md_kvm_decode_v2` parses native human 0x32 traffic into caller-owned header and records. V2 bit 0x02 selects modifier swap and bit 0x08 selects timing. V3 uses different flags and event IDs. Never pass native v2 bytes to the v3 actor decoder. Reject an invalid batch before injection.

### Phase 3.5 native state and timing

* Advertise `m2-udp-v1` alongside the media key. For these peers send local capture timestamps and the short ID from the hello. On the receiving thread create one `md_media_clock_create` per UDP loop, using the canonical 36-byte lowercase UUID and the advertised short ID. Destroy it after the last receive. Never share mutable clock access across threads.
* For negotiated M2 traffic use `md_media_receive` in place of `md_media_packet(..., 0)`. It authenticates before dispatch. A negative return drops the packet. Bit 1 requests a 100-byte UDP response to the source address. Bit 0 delivers the opened, local-time frame to render fanout. Both bits can be set. No matching fresh sample means arrival-time fallback with zero group delay.
* Authenticated MDA2 stream kind 0xfe reserves independent probe counters and replay tracking. Bytes 6 and 7 carry request/reply (1/2) and OS clock tier. The 60-byte encrypted payload carries t1, t2, t3 (big-endian i64 microseconds) and the sender UUID. The receiver records t4 locally. Replies must echo the outstanding t1 for this source. M2 election controls sampling cadence. Per-source convex hulls provide the direct offset to the receiver clock.
* `md_media_make_probe` builds and seals a fixed 100-byte MDA2 `0xfe` `kind=1` active probe/NAT-punch datagram into `out_frame_100`. It returns `0` on success or a negative error code (`-1` invalid argument, `-3` seal failure, `-99` panic). It is lock-free and thread-safe (borrowing only `&MdMediaSession` without touching `MdMediaClock`), allocates from the dedicated `0xfe` probe sequence/replay domain, and never consumes audio sequence numbers.
* Serialize `md_transfer_step` under the existing session lock. Store the returned state only when nonzero. States 0 through 9 are idle, active, completed, failed, cancelled, paused, preparing, awaiting ACK, paused while preparing, and paused while awaiting ACK. Events 1 through 10 are open sender, commit receiver, fail, cancel, pause, open receiver, arm ACK, resume, manifest, and verified ACK. Terminal states reject all subsequent events. Validate each logical chunk before writing and check final totals before committing staged data.
* KVM helpers are pure and do not retain pointers. Normalize host identity and OS priority in the adapter. `md_kvm_precedence` returns -1/0/1. `md_kvm_lease` chooses ignore, acquire, renew, preempt, swallow or swallow with reconciliation. Preserve the previous button mask on preemption for OS release. `md_kvm_key` bit 0 is the resulting OS key state and bit 1 requests injection. `md_kvm_ready` combines the RTT hold window, queue depth and opposite watermark.

## 7. CLI/Engine Decoupling Phase 1 Additive Exports (`md_control_*`)

All existing 87 `md_*` exports and frozen POD sizes remain strictly unchanged (`MD_CORE_ABI_VERSION` stays `0x00010000`). Adds `MD_INTENT_FLAG_CLI_ORIGIN = 1 << 10` (`0x0400`, outside `MD_INTENT_ORIGIN_MASK = 0x3`) and 21 `md_control_*` functions backed by `midisplay-control`:

| Symbol | Role & Ownership Contract |
| --- | --- |
| `md_control_alloc_slice` | Allocates Rust-owned `MdByteSlice` inside `MdControlRpcDispatchFn` (avoids cross-allocator UB across Swift/MSVC `/MD`). |
| `md_control_create`, `md_control_destroy` | Lifecycle for opaque `MdControlHost` owning 3-tier storage (`config.toml`/`state.json`/`secrets.json`) and dual-channel JSON-RPC 2.0 NDJSON server. |
| `md_control_start_ipc`, `md_control_stop_ipc`, `md_control_get_paths_json` | Starts/stops main control channel (`MD_CONTROL_CHANNEL_CONTROL = 0`) and restricted Agent channel (`MD_CONTROL_CHANNEL_AGENT = 1`, server unconditionally forces `AiAgent`) plus parent-directory `config.toml` watcher. |
| `md_control_broadcast_event` | Broadcasts JSON-RPC event notification with explicit `structural` (`0`/`1`) flag to subscribed clients; returns monotonic `seq`. |
| `md_control_config_get_json`, `md_control_config_set_json`, `md_control_config_unset_json`, `md_control_config_validate_toml`, `md_control_config_reload`, `md_control_config_flush`, `md_control_config_migrate_legacy_json` | Schema v1 `toml_edit` comment/order-preserving config store, 300ms debounced atomic writes, `(file_id, blake3)` self-reload suppression, and idempotent §2.5 legacy migration. |
| `md_control_state_get_json`, `md_control_state_merge_json` | Atomic `state.json` runtime persistence. |
| `md_control_secrets_get_ble_token`, `md_control_secrets_set_ble_token`, `md_control_secrets_get_peer_identity_json`, `md_control_secrets_set_peer_identity_json` | Restricted `secrets.json` store (Unix `O_CREAT\|O_EXCL` `0o600` zero-TOCTOU; Windows DPAPI `CryptProtectData` + protected user-SID DACL). |
| `md_control_resolve_target_json` | Canonical 5-step §3.1 selector resolver (`@cursor`/`@selected`/`@builtin`/`@all`, exact ID, alias/name, >=4-char prefix, `AMBIGUOUS_TARGET`). |

Every returned `MdByteSlice` is freed via existing `md_core_free_slice`.

