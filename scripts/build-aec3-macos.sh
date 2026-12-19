#!/bin/zsh
# 编译 third_party/webrtc_aec3 静态库（支持 arm64 / x86_64 双架构与 SHA-256 增量缓存）
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
AEC3_DIR="${ROOT_DIR}/third_party/webrtc_aec3"
OUT_DIR="${ROOT_DIR}/build/aec3"
mkdir -p "$OUT_DIR"

if (( $# > 0 )); then
  TARGET_ARCHS=("$@")
else
  TARGET_ARCHS=(${=ARCHS:-arm64 x86_64})
fi

SOURCES=("${(@f)$(find "${AEC3_DIR}/src" -maxdepth 1 -name '*.cc' | sort)}")
HEADERS=("${(@f)$(find "${AEC3_DIR}/include" -maxdepth 1 \( -name '*.h' -o -name 'module.modulemap' \) | sort)}")

if (( ${#SOURCES[@]} == 0 )); then
  echo "❌ 未找到 AEC3 源码文件: ${AEC3_DIR}/src/*.cc" >&2
  exit 1
fi

SDK_ARGS=()
if [[ -z "${SDKROOT:-}" && "$(xcode-select -p)" == /Library/Developer/CommandLineTools && \
      "$(xcrun --sdk macosx --show-sdk-version)" == 27.* ]]; then
  CLT_SDK=/Library/Developer/CommandLineTools/SDKs/MacOSX26.sdk
  if [[ -d "$CLT_SDK" ]]; then
    SDK_ARGS=(-isysroot "$CLT_SDK")
  fi
fi

for arch in "${TARGET_ARCHS[@]}"; do
  LIB_PATH="${OUT_DIR}/libmidisplay_aec3_${arch}.a"
  HASH_FILE="${OUT_DIR}/.sha256_${arch}"

  CXX_FLAGS=(
    -std=c++17 -O3 -fno-exceptions -fno-rtti -DNDEBUG
    -Wall -Wextra -Werror
    -target "${arch}-apple-macos13.0"
    -I "${AEC3_DIR}/include"
  )
  if [[ "$arch" == "arm64" ]]; then
    CXX_FLAGS+=(-DWEBRTC_HAS_NEON)
  fi
  if (( ${#SDK_ARGS[@]} > 0 )); then
    CXX_FLAGS+=("${SDK_ARGS[@]}")
  fi

  CURRENT_HASH="$({
    printf 'arch=%s\nflags=%s\n' "$arch" "${CXX_FLAGS[*]}"
    for f in "${HEADERS[@]}" "${SOURCES[@]}"; do
      shasum -a 256 "$f"
    done
  } | shasum -a 256 | awk '{print $1}')"

  if [[ -f "$LIB_PATH" && -f "$HASH_FILE" && "$(cat "$HASH_FILE")" == "$CURRENT_HASH" ]]; then
    continue
  fi

  OBJ_DIR="$(mktemp -d "${OUT_DIR}/obj_${arch}.XXXXXX")"
  OBJS=()
  for src in "${SOURCES[@]}"; do
    base="$(basename "$src" .cc)"
    obj="${OBJ_DIR}/${base}.o"
    xcrun clang++ "${CXX_FLAGS[@]}" -c "$src" -o "$obj"
    OBJS+=("$obj")
  done

  TMP_LIB="${OUT_DIR}/.libmidisplay_aec3_${arch}.a.$$"
  xcrun libtool -static -o "$TMP_LIB" "${OBJS[@]}"
  mv -f "$TMP_LIB" "$LIB_PATH"
  printf '%s\n' "$CURRENT_HASH" > "$HASH_FILE"
  rm -rf "$OBJ_DIR"
  echo "🔊 已编译 AEC3 静态库: ${LIB_PATH}"
done
