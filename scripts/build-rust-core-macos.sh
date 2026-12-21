#!/bin/zsh
# 编译 core-rs 静态库 libmidisplay_core.a（支持 arm64 / x86_64 双架构与 lipo 通用打包）
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
CORE_RS_DIR="${ROOT_DIR}/core-rs"
INCLUDE_DIR="${CORE_RS_DIR}/include"
OUT_DIR="${ROOT_DIR}/build/rust-core"
# Host-only tests may run while swiftc is linking the universal app.
if [[ "${MIDISPLAY_RUST_HOST_ONLY:-0}" == "1" ]]; then
  OUT_DIR="${ROOT_DIR}/build/rust-core-tests"
fi
OUT_LIB="${OUT_DIR}/libmidisplay_core.a"

export MACOSX_DEPLOYMENT_TARGET=13.0
# 规避 macOS 上 rustc 1.94.0 在 [profile.release] 同时启用 lto="thin" 与 strip="debuginfo" 时
# 导致 proc-macro dylib（rustversion）元数据加载失败（E0463，arc-swap 编译报错）；保留 LTO 与 opt-level=3。
export CARGO_PROFILE_RELEASE_STRIP="${CARGO_PROFILE_RELEASE_STRIP:-none}"

# 校验 C ABI 头文件与 Swift Clang modulemap 存在
for required_file in "${INCLUDE_DIR}/midisplay_core.h" "${INCLUDE_DIR}/module.modulemap"; do
  if [[ ! -f "$required_file" ]]; then
    echo "❌ 缺少 Rust Core C Interop 文件: ${required_file}" >&2
    exit 1
  fi
done

if (( $# > 0 )); then
  TARGET_ARCHS=("$@")
elif [[ -z "${ARCHS:-}" && "${MIDISPLAY_RUST_HOST_ONLY:-0}" == "1" ]]; then
  TARGET_ARCHS=("$(uname -m)")
else
  TARGET_ARCHS=(${=ARCHS:-arm64 x86_64})
fi

if (( ${#TARGET_ARCHS[@]} == 0 )); then
  echo "❌ 未指定目标架构（ARCHS 为空）" >&2
  exit 1
fi

ARCHIVE_SLICES=()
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

  (
    cd "$CORE_RS_DIR"
    MIDISPLAY_RUST_FEATURES="${MIDISPLAY_RUST_FEATURES:-bundled-aec3,bundled-opus}"
    cargo build -p midisplay-ffi-c --release --features "$MIDISPLAY_RUST_FEATURES" --target "$rust_target"
  )

  slice_path="${CORE_RS_DIR}/target/${rust_target}/release/libmidisplay_core.a"
  if [[ ! -f "$slice_path" ]]; then
    echo "❌ 未找到 Cargo 产出的静态库: ${slice_path}" >&2
    exit 1
  fi
  ARCHIVE_SLICES+=("$slice_path")
  NORMALIZED_ARCHS+=("$arch")
done

mkdir -p "$OUT_DIR"

NEED_PACK=1
if [[ -f "$OUT_LIB" ]]; then
  EXISTING_ARCHS="$(lipo -archs "$OUT_LIB" 2>/dev/null | tr ' ' '\n' | sort | xargs || true)"
  WANTED_ARCHS="$(printf '%s\n' "${NORMALIZED_ARCHS[@]}" | sort | xargs)"
  if [[ "$EXISTING_ARCHS" == "$WANTED_ARCHS" ]]; then
    NEED_PACK=0
    for slice in "${ARCHIVE_SLICES[@]}"; do
      if [[ "$slice" -nt "$OUT_LIB" ]]; then
        NEED_PACK=1
        break
      fi
    done
  fi
fi

if (( NEED_PACK == 1 )); then
  TMP_LIB="${OUT_DIR}/.libmidisplay_core.a.$$"
  trap 'rm -f "$TMP_LIB"' EXIT
  if (( ${#ARCHIVE_SLICES[@]} > 1 )); then
    lipo -create "${ARCHIVE_SLICES[@]}" -output "$TMP_LIB"
  else
    cp "${ARCHIVE_SLICES[1]}" "$TMP_LIB"
  fi
  mv -f "$TMP_LIB" "$OUT_LIB"
  trap - EXIT
fi

echo "🦀 已就绪 Rust Core 静态库: ${OUT_LIB}（架构: $(lipo -archs "$OUT_LIB")）"
