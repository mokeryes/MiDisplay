#!/usr/bin/env bash
# Build the standalone macOS thin-GUI staticlib (ui-gpui -> build/rust-gpui/libmidisplay_gpui.a)
# and enforce strict nm symbol isolation (all 12 GPUI + IPC symbols present, zero core-rs symbols).
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
UI_GPUI_DIR="${ROOT_DIR}/ui-gpui"
OUT_DIR="${ROOT_DIR}/build/rust-gpui"
OUT_LIB="${OUT_DIR}/libmidisplay_gpui.a"

export MACOSX_DEPLOYMENT_TARGET=13.0
export CARGO_PROFILE_RELEASE_STRIP="${CARGO_PROFILE_RELEASE_STRIP:-none}"
export CARGO_TARGET_DIR="${CARGO_TARGET_DIR:-${UI_GPUI_DIR}/target}"

# Resolve Rust 1.100.1 toolchain (required by ui-gpui edition 2024 + GPUI 0.3.0).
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

if [[ ! -f "${UI_GPUI_DIR}/probe.h" ]]; then
  echo "❌ 缺少 ui-gpui C ABI 头文件: ${UI_GPUI_DIR}/probe.h" >&2
  exit 1
fi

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

  echo "🦀 编译 libmidisplay_gpui.a (${arch} -> ${rust_target}, toolchain=${RUST_TOOLCHAIN})..."
  (
    cd "$UI_GPUI_DIR"
    cargo build --locked --release --lib --target "$rust_target"
  )

  slice_path="${CARGO_TARGET_DIR}/${rust_target}/release/libmidisplay_gpui.a"
  if [[ ! -f "$slice_path" ]]; then
    echo "❌ 未找到 Cargo 产出的 GPUI 静态库: ${slice_path}" >&2
    exit 1
  fi
  ARCHIVE_SLICES+=("$slice_path")
done

mkdir -p "$OUT_DIR"
TMP_LIB="${OUT_DIR}/.libmidisplay_gpui.a.$$"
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

EXPECTED_SYMBOLS=(
  md_run
  md_request
  md_live_snapshot
  md_name
  md_ipc_start
  md_ipc_start_with_endpoint
  md_ipc_submit_command
  md_ipc_save_prefs
  md_ipc_report_ui_state
  md_ipc_request_daemon_stop
  md_ipc_is_connected
  md_ipc_stop
)

for arch in "${NORMALIZED_ARCHS[@]}"; do
  nm_raw="$(nm --no-llvm-bc -gU -arch "$arch" "$OUT_LIB" 2>/dev/null)"
  defined_syms="$(printf '%s\n' "$nm_raw" | awk 'NF >= 3 && $2 ~ /^[A-Z]$/ { print $3 }' | sort -u)"

  missing=()
  for sym in "${EXPECTED_SYMBOLS[@]}"; do
    if ! printf '%s\n' "$defined_syms" | grep -Fxq "_${sym}"; then
      missing+=("_${sym}")
    fi
  done
  if (( ${#missing[@]} > 0 )); then
    echo "❌ ${OUT_LIB} (${arch}) 缺失 GPUI/IPC C ABI 符号:" >&2
    printf '   - %s\n' "${missing[@]}" >&2
    exit 1
  fi

  leaked="$(printf '%s\n' "$defined_syms" | grep -E '^_(md_core_|md_control_)' || true)"
  if [[ -n "$leaked" ]]; then
    echo "❌ ${OUT_LIB} (${arch}) 严禁包含 core-rs 符号，检测到泄漏:" >&2
    printf '%s\n' "$leaked" >&2
    exit 1
  fi
  echo "✅ GPUI 静态库符号与隔离校验通过 (${arch}): ${#EXPECTED_SYMBOLS[@]}/${#EXPECTED_SYMBOLS[@]} 符号齐全，零 core-rs 符号"
done

echo "🦀 已就绪 macOS GPUI 静态库: ${OUT_LIB}（架构: $(lipo -archs "$OUT_LIB")）"
