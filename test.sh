#!/bin/zsh
# 编译并运行 macOS Core 单元测试（无需 Xcode，仅依赖 CommandLineTools）
set -euo pipefail
cd "$(dirname "$0")"

ROOT_DIR="$PWD"
mkdir -p build
ARCH="${TEST_ARCH:-$(uname -m)}"
HOST_ARCH="$ARCH"
ARCHS="$HOST_ARCH" "${ROOT_DIR}/scripts/build-aec3-macos.sh"
ARCHS="$HOST_ARCH" MIDISPLAY_RUST_HOST_ONLY=1 "${ROOT_DIR}/scripts/build-rust-core-macos.sh"
TEST_BIN="build/MiDisplayTests"
CORE_SOURCES=("${(@f)$(find macos/Sources/Core -name '*.swift' | sort)}")

swiftc -Onone -swift-version 5 \
  -target "${ARCH}-apple-macos13.0" \
  -I "${ROOT_DIR}/third_party/webrtc_aec3/include" \
  -L "${ROOT_DIR}/build/aec3" \
  -lmidisplay_aec3_${HOST_ARCH} \
  -lc++ \
  -I "${ROOT_DIR}/core-rs/include" \
  -L "${ROOT_DIR}/build/rust-core" \
  -lmidisplay_core \
  "${CORE_SOURCES[@]}" \
  macos/Tests/*.swift \
  -o "$TEST_BIN"

"$TEST_BIN"

# 自动发现尚未在 macos/Tests/main.swift 中注册的 *Tests.swift 套件（零合并冲突）
RUNNER_DIR="build/extra_tests_runner"
mkdir -p "$RUNNER_DIR"
EXTRA_MAIN="$RUNNER_DIR/main.swift"
: > "$EXTRA_MAIN"

EXTRA_TEST_FILES=()
EXTRA_TEST_FUNCS=()
typeset -A SEEN_EXTRA_FUNCS

for test_file in macos/Tests/*Tests.swift(N); do
  file_added=0
  while IFS= read -r fn_name; do
    [[ -z "$fn_name" ]] && continue
    [[ -n "${SEEN_EXTRA_FUNCS[$fn_name]-}" ]] && continue
    if ! grep -v '^[[:space:]]*//' macos/Tests/main.swift | grep -Eq "(^|[^A-Za-z0-9_])${fn_name}[[:space:]]*\("; then
      SEEN_EXTRA_FUNCS[$fn_name]=1
      EXTRA_TEST_FUNCS+=("$fn_name")
      if (( file_added == 0 )); then
        EXTRA_TEST_FILES+=("$test_file")
        file_added=1
      fi
    fi
  done < <(sed -nE 's/^[[:space:]]*((public|internal)[[:space:]]+)?func[[:space:]]+(run[A-Za-z0-9_]+Tests)[[:space:]]*\(\).*/\3/p' "$test_file")
done

if (( ${#EXTRA_TEST_FUNCS[@]} > 0 )); then
  for fn_name in "${EXTRA_TEST_FUNCS[@]}"; do
    printf '%s()\n' "$fn_name" >> "$EXTRA_MAIN"
  done
  EXTRA_TEST_BIN="build/ExtraCoreTests"
  swiftc -Onone -swift-version 5 \
    -target "${ARCH}-apple-macos13.0" \
    -I "${ROOT_DIR}/third_party/webrtc_aec3/include" \
    -L "${ROOT_DIR}/build/aec3" \
    -lmidisplay_aec3_${HOST_ARCH} \
    -lc++ \
    -I "${ROOT_DIR}/core-rs/include" \
    -L "${ROOT_DIR}/build/rust-core" \
    -lmidisplay_core \
    "${CORE_SOURCES[@]}" \
    "${EXTRA_TEST_FILES[@]}" \
    "$EXTRA_MAIN" \
    -o "$EXTRA_TEST_BIN"
  "$EXTRA_TEST_BIN"
fi
