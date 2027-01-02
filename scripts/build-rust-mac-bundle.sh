#!/usr/bin/env bash
# Build the unified macOS umbrella staticlib (core-rs + ui-gpui -> build/rust-mac/libmidisplay_mac.a)
# and enforce nm symbol verification across all 119 externally visible C ABI exports.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUNDLE_DIR="${ROOT_DIR}/ui-gpui/mac-bundle"
INCLUDE_DIR="${ROOT_DIR}/core-rs/include"
OUT_DIR="${ROOT_DIR}/build/rust-mac"
OUT_LIB="${OUT_DIR}/libmidisplay_mac.a"

export MACOSX_DEPLOYMENT_TARGET=13.0
export CARGO_PROFILE_RELEASE_STRIP=none
export CARGO_TARGET_DIR="${CARGO_TARGET_DIR:-${BUNDLE_DIR}/target}"

# Resolve Rust 1.100.1 toolchain (prefer short name, fallback to host-qualified toolchain).
RUST_TOOLCHAIN=""
RUSTC_PATH=""
for candidate in "1.100.1" "1.100.1-aarch64-apple-darwin"; do
  if RUSTC_PATH="$(rustup which --toolchain "$candidate" rustc 2>/dev/null)"; then
    RUST_TOOLCHAIN="$candidate"
    break
  fi
done

if [[ -z "$RUSTC_PATH" || ! -x "$RUSTC_PATH" ]]; then
  echo "❌ 未找到 Rust 1.100.1 工具链，请先执行: rustup toolchain install 1.100.1" >&2
  exit 1
fi

export PATH="$(dirname "$RUSTC_PATH"):${PATH}"
export RUSTC="$RUSTC_PATH"

# Validate core-rs C interop headers exist.
for required_file in "${INCLUDE_DIR}/midisplay_core.h" "${INCLUDE_DIR}/module.modulemap"; do
  if [[ ! -f "$required_file" ]]; then
    echo "❌ 缺少 Rust Core C Interop 文件: ${required_file}" >&2
    exit 1
  fi
done

# Determine target architectures (CLI args > ARCHS env > default "arm64 x86_64").
RAW_ARCHS=()
if (( $# > 0 )); then
  RAW_ARCHS=("$@")
else
  read -r -a RAW_ARCHS <<< "${ARCHS:-arm64 x86_64}"
fi

if (( ${#RAW_ARCHS[@]} == 0 )); then
  echo "❌ 未指定目标架构（ARCHS 为空）" >&2
  exit 1
fi

# Deduplicate while preserving order (compatible with macOS bash 3.2).
NORMALIZED_ARCHS=()
SEEN_ARCHS=" "
for arch in "${RAW_ARCHS[@]}"; do
  [[ -z "$arch" ]] && continue
  if [[ "$SEEN_ARCHS" == *" ${arch} "* ]]; then
    continue
  fi
  SEEN_ARCHS="${SEEN_ARCHS}${arch} "
  NORMALIZED_ARCHS+=("$arch")
done

if (( ${#NORMALIZED_ARCHS[@]} == 0 )); then
  echo "❌ 未指定有效目标架构" >&2
  exit 1
fi

# Ensure required rustup targets are installed on the selected 1.100.1 toolchain.
INSTALLED_TARGETS="$(rustup target list --installed --toolchain "$RUST_TOOLCHAIN" 2>/dev/null || true)"
ensure_rust_target() {
  local target="$1"
  if ! printf '%s\n' "$INSTALLED_TARGETS" | grep -Fxq "$target"; then
    echo "⚙️ 工具链 ${RUST_TOOLCHAIN} 缺少目标 ${target}，正在自动安装..."
    rustup target add "$target" --toolchain "$RUST_TOOLCHAIN"
    INSTALLED_TARGETS="$(rustup target list --installed --toolchain "$RUST_TOOLCHAIN" 2>/dev/null || true)"
  fi
}

ARCHIVE_SLICES=()
for arch in "${NORMALIZED_ARCHS[@]}"; do
  case "$arch" in
    arm64)
      rust_target="aarch64-apple-darwin"
      ;;
    x86_64)
      rust_target="x86_64-apple-darwin"
      ;;
    *)
      echo "❌ 不支持的 macOS 目标架构: ${arch}（仅支持 arm64 / x86_64）" >&2
      exit 1
      ;;
  esac

  ensure_rust_target "$rust_target"

  echo "🦀 编译 mac-bundle (${arch} -> ${rust_target}, toolchain=${RUST_TOOLCHAIN})..."
  (
    cd "$BUNDLE_DIR"
    cargo build --locked --release --target "$rust_target"
  )

  slice_path="${CARGO_TARGET_DIR}/${rust_target}/release/libmidisplay_mac.a"
  if [[ ! -f "$slice_path" ]]; then
    echo "❌ 未找到 Cargo 产出的组合静态库: ${slice_path}" >&2
    exit 1
  fi
  ARCHIVE_SLICES+=("$slice_path")
done

mkdir -p "$OUT_DIR"
TMP_LIB="${OUT_DIR}/.libmidisplay_mac.a.$$"
cleanup() {
  rm -f "$TMP_LIB"
}
trap cleanup EXIT

if (( ${#ARCHIVE_SLICES[@]} > 1 )); then
  lipo -create "${ARCHIVE_SLICES[@]}" -output "$TMP_LIB"
else
  cp "${ARCHIVE_SLICES[0]}" "$TMP_LIB"
fi
mv -f "$TMP_LIB" "$OUT_LIB"
trap - EXIT

# Strong nm symbol verification: all 119 externally visible C ABI symbols must exist in every arch slice.
EXPECTED_SYMBOLS=(
  # midisplay-ffi-c: Lifecycle & snapshots (8)
  md_core_abi_version
  md_core_create
  md_core_shutdown
  md_core_destroy
  md_core_read_snapshot_pod
  md_core_read_snapshot_json
  md_core_free_slice
  md_core_dispatch_intent
  # midisplay-ffi-c: Audio RT, calibration & codecs (22)
  md_audio_register_local_endpoint
  md_audio_update_endpoint_latency
  md_audio_push_sys_capture_f32
  md_audio_push_mic_capture_f32
  md_audio_render_mix_f32
  md_audio_set_endpoint_user_offset_us
  md_audio_set_route_gain
  md_audio_set_sync_group
  md_audio_pump_local_capture
  md_audio_ingest_remote_packet
  md_audio_start_chirp_calibration
  md_audio_feed_calibration_capture
  md_audio_poll_calibration_result
  md_audio_bundled_aec3_enabled
  md_audio_bundled_opus_enabled
  md_audio_set_opus_fallback_enabled
  md_audio_report_peer_net_feedback
  md_audio_pump_local_capture_packets
  md_audio_pump_local_capture_fanout
  md_audio_pump_local_capture_packets_fanout
  md_clock_now_unified_us
  md_clock_feed_probe
  # midisplay-ffi-c: Clock probe & legacy MDA1 auth (2)
  md_clock_encode_mdc1_probe
  md_crypto_compute_mda1_tag64
  # midisplay-ffi-c: Phase 3.5 media crypto & clock channel (9)
  md_media_next_sequence
  md_media_public_key
  md_media_create
  md_media_destroy
  md_media_packet
  md_media_clock_create
  md_media_clock_destroy
  md_media_receive
  md_media_make_probe
  # midisplay-ffi-c: Clipboard, drag, DRR, path safety & file chunks (21)
  md_transfer_set_v3_enabled
  md_transfer_is_v3_enabled
  md_transfer_negotiate_protocol
  md_clipboard_observe_local_json
  md_clipboard_ingest_remote_json
  md_clipboard_clear_remote_file_index
  md_clipboard_validate_file_token
  md_drag_authorize_outbound_json
  md_drag_validate_and_consume_token
  md_drag_revoke
  md_transfer_upsert_summary
  md_transfer_remove_summary
  md_transfer_drr_enqueue
  md_transfer_drr_dequeue
  md_transfer_drr_cancel_flow
  md_path_sanitize_relative
  md_path_commit_staging_no_overwrite
  md_file_chunk_v3
  md_transfer_step
  md_transfer_validate_end
  md_transfer_accept_chunk
  # midisplay-ffi-c: Symmetric KVM, DisplaySync & AgentGate (25)
  md_kvm_on_local_hid_event
  md_kvm_pop_inject_batch
  md_kvm_set_engine_v3_enabled
  md_kvm_register_peer
  md_kvm_unregister_peer
  md_kvm_update_peer_rtt
  md_kvm_ingest_remote_batch
  md_kvm_ingest_mdk1
  md_kvm_tick
  md_kvm_hid_map_lookup_json
  md_kvm_decode_v2
  md_kvm_precedence
  md_kvm_effective_time
  md_kvm_idle
  md_kvm_lease
  md_kvm_race_us
  md_kvm_hold_us
  md_kvm_source_active
  md_kvm_ready
  md_kvm_key
  md_display_command_json
  md_agent_notify_sensitive_boundary
  md_agent_submit_input
  md_agent_export_audit_jsonl
  md_agent_verify_audit_jsonl
  # midisplay-ffi-c: Control-plane IPC, 3-tier storage & migration (21)
  md_control_alloc_slice
  md_control_create
  md_control_destroy
  md_control_start_ipc
  md_control_stop_ipc
  md_control_get_paths_json
  md_control_broadcast_event
  md_control_config_get_json
  md_control_config_set_json
  md_control_config_unset_json
  md_control_config_validate_toml
  md_control_config_reload
  md_control_config_flush
  md_control_config_migrate_legacy_json
  md_control_state_get_json
  md_control_state_merge_json
  md_control_secrets_get_ble_token
  md_control_secrets_set_ble_token
  md_control_secrets_get_peer_identity_json
  md_control_secrets_set_peer_identity_json
  md_control_resolve_target_json
  # bundled-aec3 (7)
  md_aec3_create
  md_aec3_destroy
  md_aec3_reset
  md_aec3_set_stream_delay_ms
  md_aec3_analyze_render
  md_aec3_process_capture
  md_aec3_get_metrics
  # midisplay-gpui-probe (4)
  md_run
  md_request
  md_live_snapshot
  md_name
)

if (( ${#EXPECTED_SYMBOLS[@]} != 119 )); then
  echo "❌ 内部校验列表长度异常: ${#EXPECTED_SYMBOLS[@]} (预期 119)" >&2
  exit 1
fi

for arch in "${NORMALIZED_ARCHS[@]}"; do
  # Use --no-llvm-bc so Apple's Xcode nm reads native Mach-O symbol tables cleanly
  # even when Rust 1.100.1 (LLVM 23) embeds newer bitcode in std/compiler_builtins objects.
  if ! nm_raw="$(nm --no-llvm-bc -gU -arch "$arch" "$OUT_LIB" 2>/dev/null)"; then
    echo "❌ nm 读取 ${OUT_LIB} (${arch}) 失败:" >&2
    nm --no-llvm-bc -gU -arch "$arch" "$OUT_LIB" >/dev/null || true
    exit 1
  fi
  defined_syms="$(printf '%s\n' "$nm_raw" | awk 'NF >= 3 && $2 ~ /^[A-Z]$/ { print $3 }' | sort -u)"
  missing=()
  for sym in "${EXPECTED_SYMBOLS[@]}"; do
    if ! printf '%s\n' "$defined_syms" | grep -Fxq "_${sym}"; then
      missing+=("_${sym}")
    fi
  done
  if (( ${#missing[@]} > 0 )); then
    echo "❌ ${OUT_LIB} (${arch}) 缺失 ${#missing[@]} / ${#EXPECTED_SYMBOLS[@]} 个必需 C ABI 符号:" >&2
    printf '   - %s\n' "${missing[@]}" >&2
    exit 1
  fi
  echo "✅ nm 符号校验通过 (${arch}): ${#EXPECTED_SYMBOLS[@]}/${#EXPECTED_SYMBOLS[@]} 符号齐全"
done

echo "🦀 已就绪 macOS 组合静态库: ${OUT_LIB}（架构: $(lipo -archs "$OUT_LIB")）"
