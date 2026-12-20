#!/usr/bin/env bash
# Build a separate host for SwiftUI. Never start the app delegate or device services.
set -euo pipefail
cd "$(dirname "$0")/.."
arch="$(uname -m)"
out=build/native-ui-review
mkdir -p "$out/Fonts"
cp Assets/Fonts/NotoSansSC.ttf Assets/Fonts/OFL.txt "$out/Fonts/"
if [[ ! -f "build/aec3/libmidisplay_aec3_${arch}.a" ]]; then
    ARCHS="$arch" ./scripts/build-aec3-macos.sh
fi
sources=()
while IFS= read -r path; do
    sources+=("$path")
done < <(find macos/Sources/Core macos/Sources/App -name '*.swift' ! -name MonitorSwitchApp.swift | sort)
swiftc -j 3 -Onone -swift-version 5 -parse-as-library -target "$arch-apple-macos13.0" \
    -I third_party/webrtc_aec3/include -L build/aec3 -lmidisplay_aec3_"$arch" -lc++ \
    "${sources[@]}" macos/tools/NativeUIReview.swift -o "$out/NativeUIReview"
"$out/NativeUIReview" "$out"
