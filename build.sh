#!/bin/zsh
# 构建 MiDisplay.app（默认通用二进制；ARCHS=arm64 ./build.sh 可只构建单一架构）
# 签名策略（优先级从高到低）：
#   1. 环境变量 CODESIGN_IDENTITY 指定证书（如 CODESIGN_IDENTITY="MiDisplay Dev" ./build.sh）
#   2. 自动探测本机钥匙串中名为 "MiDisplay Dev"（兼容旧 "MonitorSwitch Dev"）的自签名代码签名证书
#   3. 回退为 ad-hoc 签名（-）
set -euo pipefail
cd "$(dirname "$0")"

VERSION="$(tr -d '\r\n' < VERSION.txt)"
if [[ ! "$VERSION" =~ '^[0-9]+\.[0-9]+\.[0-9]+$' ]]; then
  echo "无效的 macOS 版本号: $VERSION" >&2
  exit 1
fi

APP=build/MiDisplay.app
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS"

SDK_ARGS=()
if [[ -z "${SDKROOT:-}" && "$(xcode-select -p)" == /Library/Developer/CommandLineTools && \
      "$(xcrun --sdk macosx --show-sdk-version)" == 27.* ]]; then
  # Command Line Tools 27 lacks the SwiftUI State macro plug-in shipped with Xcode.
  CLT_SDK=/Library/Developer/CommandLineTools/SDKs/MacOSX26.sdk
  if [[ -d "$CLT_SDK" ]]; then
    SDK_ARGS=(-sdk "$CLT_SDK")
  fi
fi

# 通用二进制（Apple Silicon + Intel）。只想快速出本机架构时可用 ARCHS=arm64 ./build.sh
ARCHS=(${=ARCHS:-arm64 x86_64})
SLICE_DIR="$(mktemp -d build/slices.XXXXXX)"
trap 'rm -rf "$SLICE_DIR"' EXIT
SLICES=()
for arch in "${ARCHS[@]}"; do
  swiftc -O -swift-version 5 -parse-as-library \
    "${SDK_ARGS[@]}" \
    -target "${arch}-apple-macos13.0" \
    macos/Sources/Core/*.swift \
    macos/Sources/App/*.swift \
    -o "$SLICE_DIR/MiDisplay-$arch"
  SLICES+=("$SLICE_DIR/MiDisplay-$arch")
done
lipo -create "${SLICES[@]}" -output "$APP/Contents/MacOS/MiDisplay"

cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleName</key><string>MiDisplay</string>
    <key>CFBundleDisplayName</key><string>MiDisplay</string>
    <key>CFBundleIdentifier</key><string>com.midisplay.app</string>
    <key>CFBundleExecutable</key><string>MiDisplay</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>1.0.0</string>
    <key>CFBundleVersion</key><string>1</string>
    <key>CFBundleIconFile</key><string>AppIcon</string>
    <key>LSMinimumSystemVersion</key><string>13.0</string>
    <key>LSUIElement</key><false/>
    <key>NSHighResolutionCapable</key><true/>
    <key>NSPrincipalClass</key><string>NSApplication</string>
    <key>CFBundleURLTypes</key>
    <array>
        <dict>
            <key>CFBundleURLName</key><string>com.midisplay.app</string>
            <key>CFBundleURLSchemes</key>
            <array>
                <string>midisplay</string>
                <string>monitorswitch</string>
            </array>
        </dict>
    </array>
    <key>NSBluetoothAlwaysUsageDescription</key><string>通过蓝牙连接 Redmi G Pro 27U 并控制显示器。</string>
    <key>NSLocalNetworkUsageDescription</key><string>通过局域网无线 ADB 连接并控制 Redmi G Pro 27U 显示器。</string>
</dict>
</plist>
PLIST

/usr/libexec/PlistBuddy -c "Set :CFBundleShortVersionString $VERSION" "$APP/Contents/Info.plist"
/usr/libexec/PlistBuddy -c "Set :CFBundleVersion $VERSION" "$APP/Contents/Info.plist"

# 图标（如缺失则自动用零依赖脚本重新生成 Assets/AppIcon.icns）
if [ ! -f Assets/AppIcon.icns ] && [ -f macos/tools/make_icon.swift ]; then
  swift macos/tools/make_icon.swift
fi
if [ -f Assets/AppIcon.icns ]; then
  mkdir -p "$APP/Contents/Resources"
  cp Assets/AppIcon.icns "$APP/Contents/Resources/AppIcon.icns"
fi

# 设备端工具（寄存器直写来自 Mimonitor_Toolbox/MIT；音量直写与 HPD 原子租约为本项目自研）
for jar in MtkDirectTool VolDirectTool HpdDirectTool; do
  if [ -f "android/build/${jar}.jar" ]; then
    mkdir -p "$APP/Contents/Resources"
    cp "android/build/${jar}.jar" "$APP/Contents/Resources/${jar}.jar"
  elif [ -f "Assets/${jar}.jar" ]; then
    mkdir -p "$APP/Contents/Resources"
    cp "Assets/${jar}.jar" "$APP/Contents/Resources/${jar}.jar"
  elif [ "$jar" = "HpdDirectTool" ]; then
    echo "⚠️ 未找到 android/build/HpdDirectTool.jar 或 Assets/HpdDirectTool.jar（可先运行 ./android/build-apk.sh 生成）"
  fi
done

# 显示器端蓝牙 APK：有构建产物时一并内置，供「通过 ADB 一键启用蓝牙」直接安装
if [ -f android/build/MiDisplayBLE.apk ]; then
  mkdir -p "$APP/Contents/Resources"
  cp android/build/MiDisplayBLE.apk "$APP/Contents/Resources/MiDisplayBLE.apk"
elif [ -f android/build/MonitorSwitchBLE.apk ]; then
  mkdir -p "$APP/Contents/Resources"
  cp android/build/MonitorSwitchBLE.apk "$APP/Contents/Resources/MiDisplayBLE.apk"
else
  echo "⚠️ 未找到 android/build/MiDisplayBLE.apk，本次构建不含一键蓝牙配置所需的 APK（先运行 ./android/build-apk.sh 即可内置）"
fi

# 内置 adb 二进制（消灭用户终端安装门槛；SKIP_BUNDLED_ADB=1 可显式跳过）
if [[ "${SKIP_BUNDLED_ADB:-0}" == "1" ]]; then
  echo "⚠️ 已通过 SKIP_BUNDLED_ADB=1 跳过内置 adb，本次构建将回退使用本机系统 adb"
else
  ADB_SRC=""
  if [[ -n "${BUNDLED_ADB_PATH:-}" ]]; then
    if [[ ! -f "$BUNDLED_ADB_PATH" ]]; then
      echo "❌ BUNDLED_ADB_PATH 指定的 adb 不存在: $BUNDLED_ADB_PATH" >&2
      exit 1
    fi
    ADB_SRC="$BUNDLED_ADB_PATH"
  elif [[ -f "Assets/adb" ]]; then
    ADB_SRC="Assets/adb"
  elif [[ -f "/opt/homebrew/bin/adb" ]]; then
    ADB_SRC="/opt/homebrew/bin/adb"
  elif [[ -f "/usr/local/bin/adb" ]]; then
    ADB_SRC="/usr/local/bin/adb"
  elif command -v adb >/dev/null 2>&1 && [[ -f "$(command -v adb)" ]]; then
    ADB_SRC="$(command -v adb)"
  fi

  if [[ -n "$ADB_SRC" ]]; then
    mkdir -p "$APP/Contents/Resources"
    # cp -L 解引用软链接，确保打入包内的是真实 Mach-O 二进制而非失效软链
    cp -L "$ADB_SRC" "$APP/Contents/Resources/adb"
    chmod 755 "$APP/Contents/Resources/adb"
  else
    echo "⚠️ 未找到可内置的 adb（BUNDLED_ADB_PATH / Assets/adb / 本机 PATH），本次构建不含内置 adb"
  fi
fi

SIGN_IDENTITY="${CODESIGN_IDENTITY:-}"
if [ -z "$SIGN_IDENTITY" ]; then
  if security find-identity -v -p codesigning 2>/dev/null | grep -Fq '"MiDisplay Dev"'; then
    SIGN_IDENTITY="MiDisplay Dev"
  elif security find-identity -v -p codesigning 2>/dev/null | grep -Fq '"MonitorSwitch Dev"'; then
    SIGN_IDENTITY="MonitorSwitch Dev"
  else
    SIGN_IDENTITY="-"
  fi
fi

# 先单独签名 Resources 内置的 Mach-O 可执行文件 adb，再整体签名应用包，确保 --deep --strict 严格通过
if [ -f "$APP/Contents/Resources/adb" ]; then
  codesign --force --sign "$SIGN_IDENTITY" "$APP/Contents/Resources/adb"
fi
codesign --force --deep --sign "$SIGN_IDENTITY" "$APP"
echo "✅ 构建完成: $PWD/$APP（签名: $SIGN_IDENTITY）"
