#!/bin/zsh
set -euo pipefail
cd "${0:A:h}/../.."
[[ $(uname -m) == arm64 ]]
export MACOSX_DEPLOYMENT_TARGET=13.0
export PATH="$(dirname "$(rustup which --toolchain 1.100.1 rustc)"):/opt/homebrew/opt/llvm/bin:$PATH"
export RUSTC="$(command -v rustc)"
export CARGO_TARGET_DIR="$PWD/ui-gpui/target/mac"
sdk=()
if [[ -z "${SDKROOT:-}" && "$(xcode-select -p)" == /Library/Developer/CommandLineTools && "$(xcrun --sdk macosx --show-sdk-version)" == 27.* && -d /Library/Developer/CommandLineTools/SDKs/MacOSX26.sdk ]];then sdk=(-sdk /Library/Developer/CommandLineTools/SDKs/MacOSX26.sdk);fi
base="$PWD/build/MiDisplay.app"
if [[ ! -d $base || ! -f build/aec3/libmidisplay_aec3_arm64.a ]];then ARCHS=arm64 ./build.sh;fi
mkdir -p build/g4
sources=(macos/Sources/{Core,App}/**/*.swift)
sources=(${sources:#*/MonitorSwitchApp.swift})
flags=(-swift-version 5 -target arm64-apple-macos13.0 "${sdk[@]}" -DGPUI_G3 -I third_party/webrtc_aec3/include -import-objc-header ui-gpui/probe.h)
if [[ "${1:-}" != --link ]];then
  swiftc -Onone -whole-module-optimization -emit-object -module-name MiDisplayG4 "${flags[@]}" "${sources[@]}" ui-gpui/macos/{Displays,Management,Tools,Collaboration,Audio,Arrangement,Preferences,main}.swift -o build/g4/host.o
fi
[[ "${1:-}" != --host ]] || exit 0
codesign --verify --deep --strict "$base"
dr=$(codesign -dr - "$base" 2>&1 | sed -n 's/^#\{0,1\} *designated => /designated => /p')
[[ "$dr" == *'identifier "com.midisplay.app"'* && "$dr" != *cdhash* ]]
mkdir -p build/g4
tmp=$(mktemp -d build/g4/compile.XXXXXX)
trap 'rm -rf "$tmp"' EXIT
codesign -d --extract-certificates="$tmp/cert" "$base" 2>/dev/null
identity=$(shasum -a 1 "$tmp/cert0" | awk '{print $1}')
app="$tmp/MiDisplay.app"
ditto "$base" "$app"
if [[ -f android/build/MiDisplayBLE.apk ]]; then cp android/build/MiDisplayBLE.apk "$app/Contents/Resources/"; fi
bin="$app/Contents/MacOS/MiDisplay"
rm "$bin"
cp ui-gpui/assets/AppLogo-Mac.png ui-gpui/assets/fonts/NotoSansSC-400.ttf "$app/Contents/Resources/"
cp ui-gpui/assets/fonts/OFL.txt "$app/Contents/Resources/NotoSansSC-OFL.txt"
(cd ui-gpui; cargo build --locked --lib --release --target aarch64-apple-darwin)
swiftc "${sdk[@]}" -target arm64-apple-macos13.0 -L build/aec3 -lmidisplay_aec3_arm64 -lc++ build/g4/host.o "$CARGO_TARGET_DIR/aarch64-apple-darwin/release/libmidisplay_gpui.a" \
 -framework ApplicationServices -framework CoreVideo -framework Carbon -framework AppKit -framework CoreText -framework Security -framework UserNotifications -framework QuartzCore -framework CoreGraphics -framework UniformTypeIdentifiers -framework Metal -liconv -o "$bin"
[[ $(lipo -archs "$bin") == arm64 ]]
codesign --force --sign "$identity" -r="$dr" "$app"
codesign --verify --deep --strict "$app"
req=$(codesign -dr - "$app" 2>&1)
[[ "$req" != *cdhash* && "$req" == *com.midisplay.app* ]]
dest="$PWD/build/${G3_DEST:-g4}/MiDisplay.app"
mkdir -p "${dest:h}"
if pgrep -f "^$dest/Contents/MacOS/MiDisplay( |$)" >/dev/null;then echo 'Quit MiDisplay before replacing the running build';exit 1;fi
[[ ! -d "$dest" ]] || mv "$dest" "$tmp/previous.app"
mv "$app" "$dest" || { mv "$tmp/previous.app" "$dest"; exit 1; }
echo "$dest"
