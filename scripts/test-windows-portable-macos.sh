#!/bin/zsh
# Exercise portable Windows code with the same Rust ABI used by the app.
set -euo pipefail
cd "$(dirname "$0")/.."
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
ARCHS="$(uname -m)" MIDISPLAY_RUST_HOST_ONLY=1 ./scripts/build-rust-core-macos.sh
for suite in RustCoreSmokeTests RustClipboardFileBridgeTests RustSynergyBridgeTests \
             AudioMixerTests ClipboardAndFileSyncTests SoftKvmTests; do
    sources=("windows/tests/$suite.cpp")
    case "$suite" in
        AudioMixerTests) sources+=(windows/AudioMixerEngine.cpp) ;;
        ClipboardAndFileSyncTests) sources+=(windows/ClipboardAndFileSync.cpp windows/TransferCapsuleHud.cpp) ;;
    esac
    clang++ -std=c++20 -Iwindows -Icore-rs/include -Ithird_party/webrtc_aec3/include \
        "${sources[@]}" build/rust-core-tests/libmidisplay_core.a \
        -framework Security -framework CoreFoundation -o "$work/$suite"
    "$work/$suite"
done
