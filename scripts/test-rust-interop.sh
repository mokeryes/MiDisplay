#!/bin/zsh
# Exercise the two native adapters in separate processes on macOS.
set -euo pipefail
cd "$(dirname "$0")/.."
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
src=scripts/tests/rust-interop
ARCHS="$(uname -m)" MIDISPLAY_RUST_HOST_ONLY=1 ./scripts/build-rust-core-macos.sh
lib=build/rust-core-tests/libmidisplay_core.a
clang++ -std=c++20 -Iwindows -Icore-rs/include "$src/peer.cpp" "$lib" \
    -framework Security -framework CoreFoundation -o "$work/peer"
swiftc -Onone -swift-version 5 -target "$(uname -m)-apple-macos13.0" \
    -I third_party/webrtc_aec3/include -I core-rs/include "$lib" -lc++ \
    macos/Sources/Core/**/*.swift "$src/main.swift" -o "$work/host"
"$work/host" "$work/peer"
