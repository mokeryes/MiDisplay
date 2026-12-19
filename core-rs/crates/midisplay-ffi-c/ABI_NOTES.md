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
