#!/bin/zsh
# 将已构建的 build/MiDisplay.app 打包为免卸载覆盖安装程序 MiDisplay-<version>-macOS.pkg
# 特性：
#   - 禁用 BundleIsRelocatable，始终精确覆盖 /Applications/MiDisplay.app
#   - preinstall 自动优雅退出正在运行的 MiDisplay / MonitorSwitch，避免「项目正在使用中」
#   - postinstall 清理 quarantine 并自动重新启动新版 MiDisplay.app
set -euo pipefail
cd "$(dirname "$0")/.."

VERSION="$(tr -d '\r\n' < VERSION.txt)"
APP_PATH="${1:-build/MiDisplay.app}"
OUT_PKG="${2:-build/MiDisplay-${VERSION}-macOS.pkg}"

if [[ ! -d "$APP_PATH" ]]; then
  echo "❌ 未找到已构建的应用包: $APP_PATH（请先运行 ./build.sh）" >&2
  exit 1
fi
if [[ ! -x "$APP_PATH/Contents/MacOS/MiDisplay" || ! -x "$APP_PATH/Contents/MacOS/midisplay-cli" || ! -x "$APP_PATH/Contents/Helpers/MiDisplayUI.app/Contents/MacOS/MiDisplayUI" ]]; then
  echo "❌ 应用包缺少必要的多进程组件（MiDisplay / midisplay-cli / Contents/Helpers/MiDisplayUI.app）: $APP_PATH" >&2
  exit 1
fi

WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/midisplay-pkg.XXXXXX")"
trap 'rm -rf "$WORK_DIR"' EXIT

PAYLOAD_DIR="$WORK_DIR/payload"
SCRIPTS_DIR="$WORK_DIR/scripts"
COMPONENT_PLIST="$WORK_DIR/component.plist"
COMPONENT_PKG="$WORK_DIR/MiDisplay-component.pkg"
DIST_XML="$WORK_DIR/distribution.xml"

mkdir -p "$PAYLOAD_DIR" "$SCRIPTS_DIR" "$(dirname "$OUT_PKG")"
ditto "$APP_PATH" "$PAYLOAD_DIR/MiDisplay.app"

# preinstall：优雅退出正在运行的旧版（含 MiDisplayUI / MiDisplay / 历史 MonitorSwitch）并清理历史品牌目录，确保无需手动卸载即可覆盖安装
cat > "$SCRIPTS_DIR/preinstall" <<'SCRIPT'
#!/bin/zsh
set -u

pkill -TERM -x MiDisplayUI 2>/dev/null || true
pkill -TERM -x MiDisplay 2>/dev/null || true
pkill -TERM -x MonitorSwitch 2>/dev/null || true

for _ in {1..50}; do
  if ! pgrep -x MiDisplay >/dev/null 2>&1 && ! pgrep -x MiDisplayUI >/dev/null 2>&1 && ! pgrep -x MonitorSwitch >/dev/null 2>&1; then
    break
  fi
  sleep 0.2
done

NEED_KILL_SETTLE=0
if pgrep -x MiDisplayUI >/dev/null 2>&1; then
  pkill -KILL -x MiDisplayUI 2>/dev/null || true
  NEED_KILL_SETTLE=1
fi
if pgrep -x MiDisplay >/dev/null 2>&1; then
  pkill -KILL -x MiDisplay 2>/dev/null || true
  NEED_KILL_SETTLE=1
fi
if pgrep -x MonitorSwitch >/dev/null 2>&1; then
  pkill -KILL -x MonitorSwitch 2>/dev/null || true
  NEED_KILL_SETTLE=1
fi
if (( NEED_KILL_SETTLE == 1 )); then
  sleep 0.2
fi

rm -rf "/Applications/MonitorSwitch.app" 2>/dev/null || true
exit 0
SCRIPT

# postinstall：清理隔离属性、清理 SMAppService 旧 inode 抢跑进程、安装 /usr/local/bin/midisplay 软链并以登录图形会话用户身份自动启动新版
cat > "$SCRIPTS_DIR/postinstall" <<'SCRIPT'
#!/bin/zsh
set -u

APP_DEST="/Applications/MiDisplay.app"
xattr -dr com.apple.quarantine "$APP_DEST" 2>/dev/null || true

# 若开启了开机自启（SMAppService），launchd 可能在覆盖安装窗口内从旧 inode 抢跑拉起实例导致 TCC -67068；
# 落盘后先清理任何抢跑进程，确保最终实例 100% 从新 /Applications/MiDisplay.app 启动。
if pgrep -x MiDisplayUI >/dev/null 2>&1 || pgrep -x MiDisplay >/dev/null 2>&1; then
  pkill -TERM -x MiDisplayUI 2>/dev/null || true
  pkill -TERM -x MiDisplay 2>/dev/null || true
  for _ in {1..15}; do
    if ! pgrep -x MiDisplayUI >/dev/null 2>&1 && ! pgrep -x MiDisplay >/dev/null 2>&1; then
      break
    fi
    sleep 0.1
  done
  if pgrep -x MiDisplayUI >/dev/null 2>&1; then
    pkill -KILL -x MiDisplayUI 2>/dev/null || true
  fi
  if pgrep -x MiDisplay >/dev/null 2>&1; then
    pkill -KILL -x MiDisplay 2>/dev/null || true
  fi
fi

# 更新 /usr/local/bin/midisplay 软链（应用内免提权更新替换 MiDisplay.app 后 CLI 自动同步升级）
if [[ -x "$APP_DEST/Contents/MacOS/midisplay-cli" ]]; then
  mkdir -p /usr/local/bin 2>/dev/null || true
  ln -sfn "$APP_DEST/Contents/MacOS/midisplay-cli" /usr/local/bin/midisplay 2>/dev/null || true
fi

CONSOLE_USER="$(stat -f%Su /dev/console 2>/dev/null || true)"
if [[ -n "$CONSOLE_USER" && "$CONSOLE_USER" != "root" && "$CONSOLE_USER" != "loginwindow" ]]; then
  CONSOLE_UID="$(id -u "$CONSOLE_USER" 2>/dev/null || true)"
  if [[ -n "$CONSOLE_UID" ]]; then
    launchctl asuser "$CONSOLE_UID" /usr/bin/open -a "$APP_DEST" 2>/dev/null || true
  fi
fi
exit 0
SCRIPT

chmod 755 "$SCRIPTS_DIR/preinstall" "$SCRIPTS_DIR/postinstall"

# 生成组件清单并对所有包（含外层 MiDisplay.app 与内置 MiDisplayUI.app）强制关闭 BundleIsRelocatable
pkgbuild --analyze --root "$PAYLOAD_DIR" "$COMPONENT_PLIST" >/dev/null
python3 - "$COMPONENT_PLIST" <<'PY'
import plistlib, sys
path = sys.argv[1]
with open(path, "rb") as f:
    items = plistlib.load(f)
for item in items:
    if isinstance(item, dict):
        item["BundleIsRelocatable"] = False
with open(path, "wb") as f:
    plistlib.dump(items, f)
PY

pkgbuild \
  --root "$PAYLOAD_DIR" \
  --component-plist "$COMPONENT_PLIST" \
  --scripts "$SCRIPTS_DIR" \
  --identifier "com.midisplay.app.pkg" \
  --version "$VERSION" \
  --install-location "/Applications" \
  "$COMPONENT_PKG" >/dev/null

cat > "$DIST_XML" <<EOF
<?xml version="1.0" encoding="utf-8"?>
<installer-gui-script minSpecVersion="2">
    <title>MiDisplay ${VERSION}</title>
    <domains enable_localSystem="true" enable_anywhere="false" enable_currentUserHome="false"/>
    <options customize="never" require-scripts="false" hostArchitectures="arm64,x86_64"/>
    <volume-check>
        <allowed-os-versions>
            <os-version min="13.0"/>
        </allowed-os-versions>
    </volume-check>
    <choices-outline>
        <line choice="default">
            <line choice="com.midisplay.app.pkg"/>
        </line>
    </choices-outline>
    <choice id="default"/>
    <choice id="com.midisplay.app.pkg" visible="false">
        <pkg-ref id="com.midisplay.app.pkg"/>
    </choice>
    <pkg-ref id="com.midisplay.app.pkg" version="${VERSION}" onConclusion="none">MiDisplay-component.pkg</pkg-ref>
</installer-gui-script>
EOF

PRODUCT_ARGS=(--distribution "$DIST_XML" --package-path "$WORK_DIR")
if [[ -n "${INSTALLER_SIGN_IDENTITY:-}" ]]; then
  PRODUCT_ARGS+=(--sign "$INSTALLER_SIGN_IDENTITY")
fi

productbuild "${PRODUCT_ARGS[@]}" "$OUT_PKG" >/dev/null
echo "✅ 已生成免卸载覆盖安装包: ${OUT_PKG:A}"
