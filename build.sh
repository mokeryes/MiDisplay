#!/bin/zsh
# 构建 MiDisplay.app 双进程解耦架构（默认 arm64 + x86_64 通用二进制；ARCHS=arm64 ./build.sh 可只构建单一架构）：
#   - Contents/MacOS/MiDisplay                  纯后台引擎（LSUIElement=true，仅链接 libmidisplay_core.a，零 GPUI / 零 Metal）
#   - Contents/MacOS/midisplay-cli              Rust CLI 命令行工具（universal，规避 APFS 大小写不敏感与 MiDisplay 冲突；软链为 midisplay）
#   - Contents/Helpers/MiDisplayUI.app          独立薄 UI 进程（com.midisplay.ui，仅链接 libmidisplay_gpui.a + libMiDisplayGallery.dylib，零 core-rs）
#
# 签名策略（严格由内向外 5 步独立签名，严禁 --deep 与 -r 混用，避免 ad-hoc 导致 TCC 权限失效）：
#   1. 环境变量 CODESIGN_IDENTITY 指定证书（名称或 40 位 SHA-1 指纹，显式传 "-" 则强制 ad-hoc）
#   2. 本机有效的 "Developer ID Application" 证书
#   3. 本机有效的自签名证书 "MiDisplay Dev"（兼容旧名 "MonitorSwitch Dev"）
#   4. 本机最新有效的 "Apple Development:" 证书（按 SHA-1 精确匹配，显式锚定 subject.OU，零 cdhash）
#   5. 回退为 ad-hoc 签名（-）并打印警告
set -euo pipefail
cd "$(dirname "$0")"

VERSION="$(tr -d '\r\n' < VERSION.txt)"
if [[ ! "$VERSION" =~ '^[0-9]+\.[0-9]+\.[0-9]+$' ]]; then
  echo "无效的 macOS 版本号: $VERSION" >&2
  exit 1
fi

APP=build/MiDisplay.app
UI_APP="$APP/Contents/Helpers/MiDisplayUI.app"
rm -rf "$APP"
mkdir -p \
  "$APP/Contents/MacOS" \
  "$APP/Contents/Resources" \
  "$UI_APP/Contents/MacOS" \
  "$UI_APP/Contents/Frameworks" \
  "$UI_APP/Contents/Resources"

SDK_ARGS=()
if [[ -z "${SDKROOT:-}" && "$(xcode-select -p)" == /Library/Developer/CommandLineTools && \
      "$(xcrun --sdk macosx --show-sdk-version)" == 27.* ]]; then
  # Command Line Tools 27 lacks the SwiftUI State macro plug-in shipped with Xcode.
  CLT_SDK=/Library/Developer/CommandLineTools/SDKs/MacOSX26.sdk
  if [[ -d "$CLT_SDK" ]]; then
    SDK_ARGS=(-sdk "$CLT_SDK")
  fi
fi

ROOT_DIR="$PWD"
ARCHS_STR="${ARCHS:-arm64 x86_64}"
ARCHS=(${=ARCHS_STR})

# 1. 构建并内置原生控件渲染动态库到 MiDisplayUI.app/Contents/Frameworks/（对齐 ui-gpui/src/gallery.rs:88-96）
GALLERY_LIB="$(ARCHS="$ARCHS_STR" "$ROOT_DIR/macos/Gallery/build.sh")"
cp "$GALLERY_LIB" "$UI_APP/Contents/Frameworks/libMiDisplayGallery.dylib"

# 2. 分别构建三个隔离的通用 Rust 产物：libmidisplay_core.a / midisplay CLI / libmidisplay_gpui.a
ARCHS="$ARCHS_STR" "${ROOT_DIR}/scripts/build-rust-core-macos.sh"
ARCHS="$ARCHS_STR" "${ROOT_DIR}/scripts/build-rust-cli-macos.sh"
ARCHS="$ARCHS_STR" "${ROOT_DIR}/scripts/build-rust-gpui-macos.sh"

# 3. 编译纯后台服务引擎 MiDisplay.app/Contents/MacOS/MiDisplay（零 ui-gpui、零 Metal、零 probe.h）
CORE_SOURCES=("${(@f)$(find macos/Sources/Core -name '*.swift' | sort)}")
APP_SOURCES=("${(@f)$(find macos/Sources/App -name '*.swift' | sort)}")
ENGINE_SOURCES=("${(@f)$(find macos/Sources/Engine -name '*.swift' | sort)}")
UIHOST_SOURCES=("${(@f)$(find macos/Sources/UIHost -name '*.swift' | sort)}")

SLICE_DIR="$(mktemp -d build/slices.XXXXXX)"
trap 'rm -rf "$SLICE_DIR"' EXIT

ENGINE_SLICES=()
UI_SLICES=()

for arch in "${ARCHS[@]}"; do
  echo "⚙️ 编译 MiDisplay Engine (${arch})..."
  swiftc -O -whole-module-optimization -swift-version 5 \
    -module-name MiDisplay \
    "${SDK_ARGS[@]}" \
    -target "${arch}-apple-macos13.0" \
    -I "${ROOT_DIR}/third_party/webrtc_aec3/include" \
    -I "${ROOT_DIR}/core-rs/include" \
    -L "${ROOT_DIR}/build/rust-core" \
    -lmidisplay_core \
    -lc++ \
    -framework ApplicationServices \
    -framework CoreVideo \
    -framework Carbon \
    -framework AppKit \
    -framework CoreText \
    -framework Security \
    -framework UserNotifications \
    -framework QuartzCore \
    -framework CoreGraphics \
    -framework UniformTypeIdentifiers \
    -framework CoreBluetooth \
    -framework CoreAudio \
    -framework AudioToolbox \
    -framework IOKit \
    "${CORE_SOURCES[@]}" \
    "${APP_SOURCES[@]}" \
    "${ENGINE_SOURCES[@]}" \
    -o "$SLICE_DIR/MiDisplay-$arch"
  ENGINE_SLICES+=("$SLICE_DIR/MiDisplay-$arch")

  echo "⚙️ 编译 MiDisplayUI Thin Host (${arch})..."
  swiftc -O -whole-module-optimization -swift-version 5 \
    -module-name MiDisplayUI \
    "${SDK_ARGS[@]}" \
    -target "${arch}-apple-macos13.0" \
    -import-objc-header "${ROOT_DIR}/macos/Sources/UIHost/midisplay_ui_bridge.h" \
    -L "${ROOT_DIR}/build/rust-gpui" \
    -lmidisplay_gpui \
    -lc++ -liconv \
    -framework ApplicationServices \
    -framework CoreVideo \
    -framework Carbon \
    -framework AppKit \
    -framework CoreText \
    -framework Security \
    -framework UserNotifications \
    -framework QuartzCore \
    -framework CoreGraphics \
    -framework UniformTypeIdentifiers \
    -framework Metal \
    -framework IOSurface \
    "${UIHOST_SOURCES[@]}" \
    "${ROOT_DIR}/macos/Sources/App/MenuBarIcon.swift" \
    -o "$SLICE_DIR/MiDisplayUI-$arch"
  UI_SLICES+=("$SLICE_DIR/MiDisplayUI-$arch")
done

if (( ${#ENGINE_SLICES[@]} > 1 )); then
  lipo -create "${ENGINE_SLICES[@]}" -output "$APP/Contents/MacOS/MiDisplay"
  lipo -create "${UI_SLICES[@]}" -output "$UI_APP/Contents/MacOS/MiDisplayUI"
else
  cp "${ENGINE_SLICES[1]}" "$APP/Contents/MacOS/MiDisplay"
  cp "${UI_SLICES[1]}" "$UI_APP/Contents/MacOS/MiDisplayUI"
fi
chmod 755 "$APP/Contents/MacOS/MiDisplay" "$UI_APP/Contents/MacOS/MiDisplayUI"

# 4. 内置通用架构 Rust CLI 到 MiDisplay.app/Contents/MacOS/midisplay-cli
#    （macOS 默认 APFS 大小写不敏感，必须与主引擎 MiDisplay 区分文件名，外部通过软链 midisplay -> midisplay-cli 暴露）
cp "${ROOT_DIR}/build/rust-cli/midisplay" "$APP/Contents/MacOS/midisplay-cli"
chmod 755 "$APP/Contents/MacOS/midisplay-cli"

# 5. 强断言二进制符号、inode 独立性与框架隔离（防止 APFS 覆盖或引擎/GUI 耦合回退）
ENGINE_INODE="$(stat -f '%i' "$APP/Contents/MacOS/MiDisplay")"
CLI_INODE="$(stat -f '%i' "$APP/Contents/MacOS/midisplay-cli")"
if [[ "$ENGINE_INODE" == "$CLI_INODE" ]]; then
  echo "❌ MiDisplay 与 midisplay-cli 指向同一 inode（大小写冲突覆盖）！" >&2
  exit 1
fi
for arch in "${ARCHS[@]}"; do
  if ! nm -gU -arch "$arch" "$APP/Contents/MacOS/MiDisplay" 2>/dev/null | grep -Eq ' _md_core_abi_version$'; then
    echo "❌ MiDisplay Engine (${arch}) 缺失 _md_core_abi_version 符号！" >&2
    exit 1
  fi
  if nm -gU -arch "$arch" "$APP/Contents/MacOS/MiDisplay" 2>/dev/null | grep -Eq ' _(md_run|md_ipc_)'; then
    echo "❌ MiDisplay Engine (${arch}) 检测到 GPUI/IPC 符号泄漏！" >&2
    exit 1
  fi
  if otool -L -arch "$arch" "$APP/Contents/MacOS/MiDisplay" | grep -Fq 'Metal.framework'; then
    echo "❌ MiDisplay Engine (${arch}) 检测到 Metal.framework 链接泄漏！" >&2
    exit 1
  fi
  if nm -gU -arch "$arch" "$UI_APP/Contents/MacOS/MiDisplayUI" 2>/dev/null | grep -Eq ' _(md_core_|md_control_)'; then
    echo "❌ MiDisplayUI (${arch}) 检测到 core-rs 符号泄漏！" >&2
    exit 1
  fi
done
echo "✅ 引擎与薄 UI 符号/inode/框架隔离校验通过（MiDisplay 零 GPUI/Metal；MiDisplayUI 零 core-rs）"

# 6. 写入主包 Info.plist（LSUIElement=true，后台服务引擎零 Dock 占用）
GIT_SHA="$(git rev-parse --short=7 HEAD 2>/dev/null || echo unknown)"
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
    <key>LSUIElement</key><true/>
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
    <key>NSAppleEventsUsageDescription</key><string>读取当前激活的访达窗口目录，以便将跨设备复制的文件直接粘贴到当前文件夹。</string>
    <key>NSAudioCaptureUsageDescription</key><string>采集本机系统音频以便在跨设备音频混合器中流式播放至已配对电脑或发声设备。</string>
    <key>NSMicrophoneUsageDescription</key><string>采集您选定的麦克风以便在跨设备音频混合器中共享至已配对电脑。</string>
</dict>
</plist>
PLIST

/usr/libexec/PlistBuddy -c "Set :CFBundleShortVersionString $VERSION" "$APP/Contents/Info.plist"
/usr/libexec/PlistBuddy -c "Set :CFBundleVersion $VERSION" "$APP/Contents/Info.plist"
/usr/libexec/PlistBuddy -c "Add :MiDisplayGitCommit string $GIT_SHA" "$APP/Contents/Info.plist"

# 7. 写入独立薄 UI 子包 Info.plist（com.midisplay.ui，LSUIElement=true）
cat > "$UI_APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleName</key><string>MiDisplayUI</string>
    <key>CFBundleDisplayName</key><string>MiDisplay</string>
    <key>CFBundleIdentifier</key><string>com.midisplay.ui</string>
    <key>CFBundleExecutable</key><string>MiDisplayUI</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>1.0.0</string>
    <key>CFBundleVersion</key><string>1</string>
    <key>CFBundleIconFile</key><string>AppIcon</string>
    <key>LSMinimumSystemVersion</key><string>13.0</string>
    <key>LSUIElement</key><true/>
    <key>NSHighResolutionCapable</key><true/>
    <key>NSPrincipalClass</key><string>NSApplication</string>
</dict>
</plist>
PLIST

/usr/libexec/PlistBuddy -c "Set :CFBundleShortVersionString $VERSION" "$UI_APP/Contents/Info.plist"
/usr/libexec/PlistBuddy -c "Set :CFBundleVersion $VERSION" "$UI_APP/Contents/Info.plist"
/usr/libexec/PlistBuddy -c "Add :MiDisplayGitCommit string $GIT_SHA" "$UI_APP/Contents/Info.plist"

# 图标（如缺失则自动用零依赖脚本重新生成 Assets/AppIcon.icns）
if [ ! -f Assets/AppIcon.icns ] && [ -f macos/tools/make_icon.swift ]; then
  swift macos/tools/make_icon.swift
fi
if [ -f Assets/AppIcon.icns ]; then
  cp Assets/AppIcon.icns "$APP/Contents/Resources/AppIcon.icns"
  cp Assets/AppIcon.icns "$UI_APP/Contents/Resources/AppIcon.icns"
fi

# 主仓库根路径（Worktree 下兜底查找主仓 android/build 产物，避免漏打 APK/JAR）
GIT_COMMON_DIR="$(git rev-parse --git-common-dir 2>/dev/null || true)"
MAIN_REPO_ROOT=""
if [[ -n "$GIT_COMMON_DIR" && -d "$GIT_COMMON_DIR" ]]; then
  MAIN_REPO_ROOT="$(cd "$GIT_COMMON_DIR/.." && pwd)"
fi

# 设备端工具（寄存器直写来自 Mimonitor_Toolbox/MIT；音量直写与 HPD 原子租约为本项目自研）
for jar in MtkDirectTool VolDirectTool HpdDirectTool; do
  if [ -f "android/build/${jar}.jar" ]; then
    cp "android/build/${jar}.jar" "$APP/Contents/Resources/${jar}.jar"
  elif [ -f "Assets/${jar}.jar" ]; then
    cp "Assets/${jar}.jar" "$APP/Contents/Resources/${jar}.jar"
  elif [[ -n "$MAIN_REPO_ROOT" && -f "${MAIN_REPO_ROOT}/android/build/${jar}.jar" ]]; then
    cp "${MAIN_REPO_ROOT}/android/build/${jar}.jar" "$APP/Contents/Resources/${jar}.jar"
  elif [ "$jar" = "HpdDirectTool" ]; then
    echo "⚠️ 未找到 android/build/HpdDirectTool.jar 或 Assets/HpdDirectTool.jar（可先运行 ./android/build-apk.sh 生成）"
  fi
done

# 显示器端蓝牙 APK：有构建产物时一并内置，供「通过 ADB 一键启用蓝牙」直接安装
BLE_APK_SRC=""
if [[ -n "${MIDISPLAY_BLE_APK_PATH:-}" ]]; then
  if [[ ! -f "$MIDISPLAY_BLE_APK_PATH" ]]; then
    echo "❌ MIDISPLAY_BLE_APK_PATH 指定的 APK 不存在: $MIDISPLAY_BLE_APK_PATH" >&2
    exit 1
  fi
  BLE_APK_SRC="$MIDISPLAY_BLE_APK_PATH"
elif [[ -f "android/build/MiDisplayBLE.apk" ]]; then
  BLE_APK_SRC="android/build/MiDisplayBLE.apk"
elif [[ -f "Assets/MiDisplayBLE.apk" ]]; then
  BLE_APK_SRC="Assets/MiDisplayBLE.apk"
elif [[ -n "$MAIN_REPO_ROOT" && -f "${MAIN_REPO_ROOT}/android/build/MiDisplayBLE.apk" ]]; then
  BLE_APK_SRC="${MAIN_REPO_ROOT}/android/build/MiDisplayBLE.apk"
elif [[ -f "android/build/MonitorSwitchBLE.apk" ]]; then
  BLE_APK_SRC="android/build/MonitorSwitchBLE.apk"
elif [[ -f "Assets/MonitorSwitchBLE.apk" ]]; then
  BLE_APK_SRC="Assets/MonitorSwitchBLE.apk"
elif [[ -n "$MAIN_REPO_ROOT" && -f "${MAIN_REPO_ROOT}/android/build/MonitorSwitchBLE.apk" ]]; then
  BLE_APK_SRC="${MAIN_REPO_ROOT}/android/build/MonitorSwitchBLE.apk"
fi

if [[ -n "$BLE_APK_SRC" ]]; then
  cp "$BLE_APK_SRC" "$APP/Contents/Resources/MiDisplayBLE.apk"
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
    cp -L "$ADB_SRC" "$APP/Contents/Resources/adb"
    chmod 755 "$APP/Contents/Resources/adb"
  else
    echo "⚠️ 未找到可内置的 adb（BUNDLED_ADB_PATH / Assets/adb / 本机 PATH），本次构建不含内置 adb"
  fi
fi

# 随包分发许可证与第三方开源声明（满足 libopus / webrtc_aec3 BSD-3-Clause 二进制分发条款）
for doc in LICENSE THIRD_PARTY_LICENSES.md; do
  if [ -f "$doc" ]; then
    cp "$doc" "$APP/Contents/Resources/$doc"
  fi
done

KEYCHAIN_ARGS=()
if [[ -n "${CODESIGN_KEYCHAIN:-}" ]]; then
  KEYCHAIN_ARGS=(--keychain "$CODESIGN_KEYCHAIN")
fi

pick_valid_identity() {
  local pattern="$1"
  local identities_output=""
  if [[ -n "${CODESIGN_KEYCHAIN:-}" ]]; then
    identities_output="$(security find-identity -v -p codesigning "$CODESIGN_KEYCHAIN" 2>/dev/null || true)"
  else
    identities_output="$(security find-identity -v -p codesigning 2>/dev/null || true)"
  fi
  printf '%s\n' "$identities_output" | python3 -c '
import re, sys
pat = re.compile(sys.argv[1])
for line in sys.stdin:
    if "CSSMERR_" in line:
        continue
    m = re.match(r"^\s*\d+\)\s+([0-9A-Fa-f]{40})\s+\"([^\"]+)\"", line)
    if m and pat.search(m.group(2)):
        print(f"{m.group(1).upper()}|{m.group(2)}")
        sys.exit(0)
' "$pattern"
}

extract_cert_ou() {
  local identity="$1"
  local cert_query_args=()
  if [[ -n "${CODESIGN_KEYCHAIN:-}" ]]; then
    cert_query_args=("$CODESIGN_KEYCHAIN")
  fi
  python3 - "$identity" "${cert_query_args[@]}" <<'PY'
import re, subprocess, sys
identity = sys.argv[1].strip()
keychains = sys.argv[2:]
is_sha1 = bool(re.fullmatch(r"[0-9A-Fa-f]{40}", identity))

cmd = ["security", "find-certificate", "-a", "-Z", "-p"]
if not is_sha1:
    cmd += ["-c", identity]
cmd += keychains
out = subprocess.check_output(cmd, stderr=subprocess.DEVNULL).decode("utf-8", "ignore")

blocks = re.split(r"(?=SHA-256 hash:)", out)
target_pem = None
for blk in blocks:
    pem_m = re.search(r"-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----", blk, re.S)
    if not pem_m:
        continue
    if is_sha1:
        sha1_m = re.search(r"SHA-1 hash:\s*([0-9A-Fa-f]{40})", blk)
        if sha1_m and sha1_m.group(1).upper() == identity.upper():
            target_pem = pem_m.group(0)
            break
    else:
        target_pem = pem_m.group(0)
        break

if not target_pem:
    sys.exit(0)

subj = subprocess.check_output(
    ["openssl", "x509", "-noout", "-subject", "-nameopt", "RFC2253"],
    input=target_pem.encode(),
    stderr=subprocess.DEVNULL,
).decode("utf-8", "ignore")
m = re.search(r"(?:^|,)OU=([^,\n]+)", subj)
if m:
    print(m.group(1).strip())
PY
}

SIGN_IDENTITY="${CODESIGN_IDENTITY:-}"
SIGN_LABEL=""

if [[ -n "$SIGN_IDENTITY" ]]; then
  if [[ "$SIGN_IDENTITY" == "-" ]]; then
    SIGN_LABEL="ad-hoc (-)"
  else
    if [[ ! "$SIGN_IDENTITY" =~ '^[0-9A-Fa-f]{40}$' ]]; then
      RESOLVED="$(pick_valid_identity "^$(printf '%s' "$SIGN_IDENTITY" | sed 's/[][\.^$*+?(){}|/\\]/\\&/g')$")"
      if [[ -n "$RESOLVED" ]]; then
        SIGN_IDENTITY="${RESOLVED%%|*}"
        SIGN_LABEL="${RESOLVED#*|}"
      else
        SIGN_LABEL="$SIGN_IDENTITY"
      fi
    else
      SIGN_LABEL="$SIGN_IDENTITY"
      LABEL_LOOKUP="$(
        if [[ -n "${CODESIGN_KEYCHAIN:-}" ]]; then
          security find-identity -v -p codesigning "$CODESIGN_KEYCHAIN" 2>/dev/null || true
        else
          security find-identity -v -p codesigning 2>/dev/null || true
        fi | awk -v sha="${SIGN_IDENTITY:u}" 'toupper($2)==sha { sub(/^[^"]*"/,""); sub(/"[^"]*$/,""); print; exit }'
      )"
      if [[ -n "$LABEL_LOOKUP" ]]; then
        SIGN_LABEL="$LABEL_LOOKUP"
      fi
    fi
  fi
else
  for pattern in \
    '^Developer ID Application:' \
    '^MiDisplay Dev$' \
    '^MonitorSwitch Dev$' \
    '^Apple Development:'; do
    PICKED="$(pick_valid_identity "$pattern")"
    if [[ -n "$PICKED" ]]; then
      SIGN_IDENTITY="${PICKED%%|*}"
      SIGN_LABEL="${PICKED#*|}"
      break
    fi
  done
  if [[ -z "$SIGN_IDENTITY" ]]; then
    SIGN_IDENTITY="-"
    SIGN_LABEL="ad-hoc (-)"
  fi
fi

CERT_OU=""
if [[ "$SIGN_IDENTITY" != "-" && "$SIGN_LABEL" == Apple\ Development:* ]]; then
  CERT_OU="$(extract_cert_ou "$SIGN_IDENTITY")"
fi

EXTRA_DEV_ID_ARGS=()
if [[ "$SIGN_IDENTITY" != "-" && "$SIGN_LABEL" == Developer\ ID\ Application:* ]]; then
  EXTRA_DEV_ID_ARGS=(--options runtime --timestamp)
fi

# === 严格由内向外 5 步独立签名（Spec §1.2.1 & AGENTS.md §1，严禁 --deep 与 -r 混用）===

# Step 1: 签名 MiDisplayUI.app 内置原生控件动态库
codesign --force "${KEYCHAIN_ARGS[@]}" "${EXTRA_DEV_ID_ARGS[@]}" --sign "$SIGN_IDENTITY" \
  "$UI_APP/Contents/Frameworks/libMiDisplayGallery.dylib"
codesign --verify --strict "$UI_APP/Contents/Frameworks/libMiDisplayGallery.dylib"

# Step 2: 签名独立薄 GUI 子包 Contents/Helpers/MiDisplayUI.app（显式锚定 com.midisplay.ui + subject.OU）
UI_SIGN_ARGS=(--force "${KEYCHAIN_ARGS[@]}" "${EXTRA_DEV_ID_ARGS[@]}" --sign "$SIGN_IDENTITY")
if [[ -n "$CERT_OU" ]]; then
  UI_SIGN_ARGS+=(
    -r="designated => identifier \"com.midisplay.ui\" and anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.1] /* exists */ and certificate leaf[subject.OU] = \"${CERT_OU}\""
  )
fi
codesign "${UI_SIGN_ARGS[@]}" "$UI_APP"
codesign --verify --deep --strict "$UI_APP"

# Step 3: 单独签名 Resources 内置 adb
if [[ -f "$APP/Contents/Resources/adb" ]]; then
  codesign --force "${KEYCHAIN_ARGS[@]}" "${EXTRA_DEV_ID_ARGS[@]}" --sign "$SIGN_IDENTITY" \
    "$APP/Contents/Resources/adb"
fi

# Step 4: 单独签名通用 CLI 二进制 Contents/MacOS/midisplay-cli
codesign --force "${KEYCHAIN_ARGS[@]}" "${EXTRA_DEV_ID_ARGS[@]}" --sign "$SIGN_IDENTITY" \
  "$APP/Contents/MacOS/midisplay-cli"
codesign --verify --strict "$APP/Contents/MacOS/midisplay-cli"

# Step 5: 签名主服务引擎包 MiDisplay.app（显式锚定 com.midisplay.app + subject.OU，零 cdhash）
APP_SIGN_ARGS=(--force "${KEYCHAIN_ARGS[@]}" "${EXTRA_DEV_ID_ARGS[@]}" --sign "$SIGN_IDENTITY")
if [[ -n "$CERT_OU" ]]; then
  APP_SIGN_ARGS+=(
    -r="designated => identifier \"com.midisplay.app\" and anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.1] /* exists */ and certificate leaf[subject.OU] = \"${CERT_OU}\""
  )
fi
codesign "${APP_SIGN_ARGS[@]}" "$APP"
codesign --verify --deep --strict "$APP"

DR_LINE="$(codesign -dr - "$APP" 2>&1 | grep -E '^(# )?designated =>' | head -n 1 || true)"
UI_DR_LINE="$(codesign -dr - "$UI_APP" 2>&1 | grep -E '^(# )?designated =>' | head -n 1 || true)"
if [[ "$SIGN_IDENTITY" == "-" ]]; then
  echo "⚠️ 本次回退使用 ad-hoc (-) 签名，macOS「设备控制和数据访问（辅助功能）」权限在更新后会失效。"
  echo "   免费永久解决：运行 ./scripts/setup-signing.sh local-cert 创建 10 年本机签名证书。"
else
  echo "🔐 代码签名: $SIGN_LABEL (${SIGN_IDENTITY})"
  [[ -n "$DR_LINE" ]] && echo "   App: ${DR_LINE#\# }"
  [[ -n "$UI_DR_LINE" ]] && echo "   UI:  ${UI_DR_LINE#\# }"
  if grep -Fq 'cdhash' <<< "$DR_LINE" || grep -Fq 'cdhash' <<< "$UI_DR_LINE"; then
    echo "❌ 稳定签名后的 Designated Requirement 意外包含 cdhash！App=${DR_LINE} | UI=${UI_DR_LINE}" >&2
    exit 1
  fi
fi
echo "✅ 构建完成: $PWD/$APP（版本: $VERSION，签名: $SIGN_LABEL）"
echo "   - MiDisplay:               $(lipo -archs "$APP/Contents/MacOS/MiDisplay")"
echo "   - midisplay-cli:           $(lipo -archs "$APP/Contents/MacOS/midisplay-cli")"
echo "   - MiDisplayUI:             $(lipo -archs "$UI_APP/Contents/MacOS/MiDisplayUI")"
echo "   - libMiDisplayGallery.dylib: $(lipo -archs "$UI_APP/Contents/Frameworks/libMiDisplayGallery.dylib")"
