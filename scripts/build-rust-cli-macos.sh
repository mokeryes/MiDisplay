#!/bin/zsh
# 编译通用架构 macOS CLI 工具 build/rust-cli/midisplay（支持 arm64 / x86_64 双架构与 lipo 打包）
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
CORE_RS_DIR="${ROOT_DIR}/core-rs"
OUT_DIR="${ROOT_DIR}/build/rust-cli"
OUT_BIN="${OUT_DIR}/midisplay"

export MACOSX_DEPLOYMENT_TARGET=13.0
export CARGO_PROFILE_RELEASE_STRIP="${CARGO_PROFILE_RELEASE_STRIP:-none}"

if (( $# > 0 )); then
  TARGET_ARCHS=("$@")
else
  TARGET_ARCHS=(${=ARCHS:-arm64 x86_64})
fi

if (( ${#TARGET_ARCHS[@]} == 0 )); then
  echo "❌ 未指定目标架构（ARCHS 为空）" >&2
  exit 1
fi

BIN_SLICES=()
NORMALIZED_ARCHS=()
typeset -A SEEN_ARCHS

for arch in "${TARGET_ARCHS[@]}"; do
  if [[ -n "${SEEN_ARCHS[$arch]-}" ]]; then
    continue
  fi
  SEEN_ARCHS[$arch]=1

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

  echo "🦀 编译 midisplay CLI (${arch} -> ${rust_target})..."
  (
    cd "$CORE_RS_DIR"
    cargo build -p midisplay-cli --release --target "$rust_target"
  )

  slice_path="${CORE_RS_DIR}/target/${rust_target}/release/midisplay"
  if [[ ! -f "$slice_path" ]]; then
    echo "❌ 未找到 Cargo 产出的 CLI 二进制: ${slice_path}" >&2
    exit 1
  fi
  BIN_SLICES+=("$slice_path")
  NORMALIZED_ARCHS+=("$arch")
done

mkdir -p "$OUT_DIR"
TMP_BIN="${OUT_DIR}/.midisplay.$$"
trap 'rm -f "$TMP_BIN"' EXIT

if (( ${#BIN_SLICES[@]} > 1 )); then
  lipo -create "${BIN_SLICES[@]}" -output "$TMP_BIN"
else
  cp "${BIN_SLICES[1]}" "$TMP_BIN"
fi
chmod 755 "$TMP_BIN"
mv -f "$TMP_BIN" "$OUT_BIN"
trap - EXIT

echo "🦀 已就绪 macOS CLI 二进制: ${OUT_BIN}（架构: $(lipo -archs "$OUT_BIN")）"
