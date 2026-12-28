#!/bin/zsh
# Exercise portable Windows code with the same Rust ABI used by the app.
set -euo pipefail
cd "$(dirname "$0")/.."
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
ARCHS="$(uname -m)" MIDISPLAY_RUST_HOST_ONLY=1 ./scripts/build-rust-core-macos.sh
for suite in RustCoreSmokeTests RustClipboardFileBridgeTests RustSynergyBridgeTests \
             DisplayHandoffWireTests MacHandoffTests MacHandoffHardwareTests \
             AudioMixerTests ClipboardAndFileSyncTests SoftKvmTests InputServiceTests; do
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
# Pure C++20 display-constants convergence engine + legacy peer protocol suite (no Rust / Win32 dependency).
# SystemDisplay.cpp is compiled in its non-Win32 stub form so the CCD rotation-memory API shape stays honest.
clang++ -std=c++20 -Wall -Wextra -Werror -Iwindows \
    windows/tests/DisplayConstantsConvergenceTests.cpp windows/SystemDisplay.cpp \
    -o "$work/DisplayConstantsConvergenceTests"
"$work/DisplayConstantsConvergenceTests"
clang++ -std=c++20 -Iwindows -Icore-rs/include windows/tests/PeerTests.cpp -o "$work/PeerTests"
"$work/PeerTests"
# Legacy SystemDisplay / Config-facing suites must keep compiling against the extended (default-arg compatible) APIs.
clang++ -std=c++20 -Iwindows -Icore-rs/include -fsyntax-only windows/tests/SystemDisplayTests.cpp
for test_src in ui-gpui/windows/tests/bridge_protocol_tests.cpp ui-gpui/windows/tests/test_wave*.cpp(N); do
    [[ -f "$test_src" ]] || continue
    test_name="${${test_src:t}:r}"
    clang++ -std=c++20 -Wall -Wextra -Werror -O2 -Iui-gpui/windows -Iwindows \
        "$test_src" -o "$work/gpui-$test_name"
    "$work/gpui-$test_name"
done
