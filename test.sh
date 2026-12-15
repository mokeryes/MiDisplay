#!/bin/zsh
# 编译并运行 macOS Core 单元测试（无需 Xcode，仅依赖 CommandLineTools）
set -euo pipefail
cd "$(dirname "$0")"

mkdir -p build
ARCH="${TEST_ARCH:-$(uname -m)}"
TEST_BIN="build/MiDisplayTests"
CORE_SOURCES=("${(@f)$(find macos/Sources/Core -name '*.swift' | sort)}")

swiftc -Onone -swift-version 5 \
  -target "${ARCH}-apple-macos13.0" \
  "${CORE_SOURCES[@]}" \
  macos/Tests/*.swift \
  -o "$TEST_BIN"

"$TEST_BIN"

# 独立运行拆分出的测试套件（无需改动 macos/Tests/main.swift，避免多分支合并冲突）
RUNNER_DIR="build/bundled_adb_runner"
mkdir -p "$RUNNER_DIR"
printf 'runBundledAdbTests()\n' > "$RUNNER_DIR/main.swift"
BUNDLED_ADB_TEST_BIN="build/BundledAdbTests"

swiftc -Onone -swift-version 5 \
  -target "${ARCH}-apple-macos13.0" \
  "${CORE_SOURCES[@]}" \
  macos/Tests/BundledAdbTests.swift \
  "$RUNNER_DIR/main.swift" \
  -o "$BUNDLED_ADB_TEST_BIN"

"$BUNDLED_ADB_TEST_BIN"
