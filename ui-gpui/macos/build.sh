#!/bin/zsh
set -eu
set -o pipefail
cd "${0:A:h}/.."
[[ $(uname -m) == arm64 ]] || { echo "This probe targets Apple Silicon"; exit 1; }
export MACOSX_DEPLOYMENT_TARGET=13.0
export PATH="$(dirname "$(rustup which --toolchain 1.100.1 rustc)"):$PATH"
export RUSTC="$(command -v rustc)"
export CARGO_TARGET_DIR="$PWD/target/mac"
out="$PWD/../build"
mkdir -p "$out"
base="$out/MiDisplay.app"
if [[ ! -d $base ]]; then (cd .. && ARCHS=arm64 ./build.sh); fi
codesign --verify --deep --strict "$base"
# Reuse the verified local build's exact signing leaf and DR, with an isolated app identifier.
dr=$(codesign -dr - "$base" 2>&1 | sed -n 's/^#\{0,1\} *designated => /designated => /p')
[[ "$dr" == *'identifier "com.midisplay.app"'* && "$dr" != *cdhash* ]] || { echo "Missing stable baseline DR";exit 1; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
codesign -d --extract-certificates="$tmp/cert" "$base" 2>/dev/null
identity=$(shasum -a 1 "$tmp/cert0" | awk '{print $1}')
app="$tmp/MiDisplay-G2.app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
cp assets/AppLogo-Mac.png "$app/Contents/Resources/AppLogo-Mac.png"
cp assets/fonts/OFL.txt "$app/Contents/Resources/NotoSansSC-OFL.txt"
cp assets/fonts/NotoSansSC-400.ttf "$app/Contents/Resources/"
cat >"$app/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict>
<key>CFBundleIdentifier</key><string>com.midisplay.app.g2</string>
<key>CFBundleName</key><string>MiDisplay G2</string>
<key>CFBundleExecutable</key><string>MiDisplay-G2</string>
<key>CFBundleVersion</key><string>1</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>LSMinimumSystemVersion</key><string>13.0</string>
<key>NSHighResolutionCapable</key><true/>
<key>LSUIElement</key><true/>
</dict></plist>
PLIST
cargo build --locked --lib --release --features snapshots --target aarch64-apple-darwin
bin="$app/Contents/MacOS/MiDisplay-G2"
swiftc -O -swift-version 5 -target arm64-apple-macos13.0 -import-objc-header probe.h macos/main.swift \
 "$CARGO_TARGET_DIR/aarch64-apple-darwin/release/libmidisplay_gpui.a" \
 -framework ApplicationServices -framework CoreVideo -framework Carbon -framework AppKit \
 -framework CoreText -framework Security -framework UserNotifications -framework QuartzCore \
 -framework CoreGraphics -framework UniformTypeIdentifiers -framework Metal -liconv -o "$bin"
[[ $(lipo -archs "$bin") == arm64 ]]
codesign --force --sign "$identity" -r="${dr/com.midisplay.app/com.midisplay.app.g2}" "$app"
codesign --verify --deep --strict "$app"
req=$(codesign -dr - "$app" 2>&1)
[[ "$req" != *cdhash* && "$req" == *com.midisplay.app.g2* ]]
if [[ "${1:-}" == --stage ]]; then
  out="$out/stage"
  mkdir -p "$out"
fi
dest="$out/MiDisplay-G2.app"
if pgrep -f "^$dest/Contents/MacOS/MiDisplay-G2( |$)" >/dev/null; then
  echo "Close the running G2 probe before replacing it." >&2
  exit 1
fi
ditto "$app" "$dest"
codesign --verify --deep --strict "$dest"
echo "$dest"
