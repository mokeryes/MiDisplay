#!/bin/zsh
# MiDisplay 双端混合发布工作流（方式一）—— macOS 本地一键构建、签名校验与 GitHub Release 上传脚本
#
# 设计分工：
#   - 云端 GitHub Actions（ubuntu-latest + windows-2022）：推送 vX.Y.Z 标签后自动用固定密钥编译签名版
#     MiDisplayBLE-X.Y.Z.apk，并编译、冒烟测试、上传 Windows 安装包（彻底绕开云端 macos-15 节点 15 分钟排队超时）。
#   - 本机 macOS（本脚本）：拉取云端刚签好名的 MiDisplayBLE-X.Y.Z.apk + 缓存官方通用架构 adb，
#     执行 ./test.sh -> ./build.sh（本机钥匙串稳定证书签名，严禁退化为 ad-hoc/cdhash）-> ./scripts/package-pkg.sh，
#     并将 MiDisplay-X.Y.Z-macOS.{pkg,zip,SHA256SUMS.txt} 合并上传至同一个 GitHub Release。
#
# 常用用法：
#   1. 一键打标签推送 + 本机编 Mac 包上传 + 等待云端 Windows 包合流（完整发版推荐）：
#        ./scripts/release-macos-local.sh --push-tag --wait-windows
#   2. 已推送过 vX.Y.Z 标签，仅在本机打包并上传/更新 macOS 产物：
#        ./scripts/release-macos-local.sh
#   3. 仅在本机完整演练发版构建与签名校验（不推送标签、不上传 GitHub Release）：
#        ./scripts/release-macos-local.sh --build-only

set -euo pipefail
cd "$(dirname "$0")/.."
ROOT_DIR="$PWD"

PUSH_TAG=0
WAIT_WINDOWS=0
BUILD_ONLY=0
ALLOW_ADHOC=0
EXPLICIT_TAG=""

usage() {
  cat <<'EOF'
用法: ./scripts/release-macos-local.sh [选项] [vX.Y.Z]

选项:
  --push-tag       校验工作区干净且双端版本号一致后，创建并推送 main 与 vX.Y.Z 标签（触发云端 APK + Windows 构建）
  --wait-windows   上传完 macOS 产物后，继续等待云端 Windows 构建完成并核验双端全量 Release 资产
  --build-only     仅在本机执行完整单元测试、APK/通用 adb 内置、稳定签名校验与 .pkg/.zip 打包，不上传 Release
  --allow-adhoc    允许在无稳定代码签名证书时以 ad-hoc (-) 签名继续（正式发版严禁开启）
  -h, --help       显示本帮助信息
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --push-tag)
      PUSH_TAG=1
      shift
      ;;
    --wait-windows)
      WAIT_WINDOWS=1
      shift
      ;;
    --build-only|--no-upload)
      BUILD_ONLY=1
      shift
      ;;
    --allow-adhoc)
      ALLOW_ADHOC=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    v*|[0-9]*.[0-9]*.[0-9]*)
      EXPLICIT_TAG="$1"
      shift
      ;;
    *)
      echo "❌ 未知参数: $1" >&2
      usage >&2
      exit 1
      ;;
  esac
done

VERSION="$(tr -d '\r\n' < VERSION.txt)"
if [[ ! "$VERSION" =~ '^[0-9]+\.[0-9]+\.[0-9]+$' ]]; then
  echo "❌ VERSION.txt 版本号格式无效: $VERSION" >&2
  exit 1
fi

if [[ -n "$EXPLICIT_TAG" ]]; then
  CLEAN_EXPLICIT="${EXPLICIT_TAG#v}"
  if [[ "$CLEAN_EXPLICIT" != "$VERSION" ]]; then
    echo "❌ 指定标签版本 ($EXPLICIT_TAG) 与 VERSION.txt ($VERSION) 不一致，请先统一版本号。" >&2
    exit 1
  fi
fi
RELEASE_TAG="v${VERSION}"

# 校验 Windows 端 Version.h 与 VERSION.txt 完全一致，防止双端发版版本号漂移
if [[ -f "windows/Version.h" ]]; then
  WIN_VER="$(sed -n 's/^#define MIDISPLAY_VERSION_STR "\([^"]*\)".*/\1/p' windows/Version.h | head -n 1)"
  if [[ -n "$WIN_VER" && "$WIN_VER" != "$VERSION" ]]; then
    echo "❌ windows/Version.h ($WIN_VER) 与 VERSION.txt ($VERSION) 版本号不一致！" >&2
    exit 1
  fi
fi

# 自动解析 GitHub owner/repo，免除本地未执行 gh repo set-default 时的报错
detect_repo() {
  if [[ -n "${GITHUB_REPO:-}" ]]; then
    echo "$GITHUB_REPO"
    return 0
  fi
  local origin_url
  origin_url="$(git remote get-url origin 2>/dev/null || true)"
  if [[ "$origin_url" =~ 'github\.com[:/]([^/]+/[^/.]+)(\.git)?$' ]]; then
    echo "${match[1]}"
    return 0
  fi
  echo "❌ 无法从 git remote origin 解析 GitHub 仓库名，请设置环境变量 GITHUB_REPO=owner/repo" >&2
  return 1
}

REPO="$(detect_repo)"
echo "📦 目标发布版本: ${RELEASE_TAG}（仓库: ${REPO}）"

if ! command -v gh >/dev/null 2>&1; then
  echo "❌ 未安装 GitHub CLI (gh)，请先运行: brew install gh && gh auth login" >&2
  exit 1
fi

if [[ "$PUSH_TAG" == "1" ]]; then
  if [[ "$BUILD_ONLY" == "1" ]]; then
    echo "❌ --push-tag 与 --build-only 不能同时使用。" >&2
    exit 1
  fi
  if [[ -n "$(git status --porcelain)" ]]; then
    echo "❌ 当前 Git 工作区存在未提交改动，请先提交后再使用 --push-tag 发版。" >&2
    git status --short >&2
    exit 1
  fi
  CURRENT_BRANCH="$(git rev-parse --abbrev-ref HEAD)"
  echo "🚀 正在打标签 ${RELEASE_TAG} 并推送分支 ${CURRENT_BRANCH} 与标签到 origin（触发云端 APK + Windows 构建）..."
  git tag -f "$RELEASE_TAG"
  git push origin "$CURRENT_BRANCH"
  git push -f origin "$RELEASE_TAG"
fi

OUT_DIR="$ROOT_DIR/build/release/${VERSION}"
STAGE_BLE_DIR="$OUT_DIR/.ble-stage"
rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR" "$STAGE_BLE_DIR" "android/build"

APK_OUT="$OUT_DIR/MiDisplayBLE-${VERSION}.apk"
APK_SUM_OUT="$OUT_DIR/MiDisplayBLE-${VERSION}-SHA256SUMS.txt"

# 获取固定密钥签名的 MiDisplayBLE-${VERSION}.apk（及最新设备端 JAR）：
#   1. 若显式提供本地 ANDROID_KEYSTORE_PATH，则直接本地固定密钥编译；
#   2. 优先从云端 Windows build and release 工作流的 build-apk 阶段（ubuntu-latest，约 25 秒完成）拉取 release-ble-assets；
#   3. 若 GitHub Release 已存在同名签名 APK，则回退直接从 Release 下载并校验 SHA-256。
fetch_signed_ble_assets() {
  if [[ -n "${ANDROID_KEYSTORE_PATH:-}" ]]; then
    echo "🔑 检测到本地 ANDROID_KEYSTORE_PATH，正在使用固定密钥本地编译 MiDisplayBLE.apk..."
    ANDROID_REQUIRE_KEYSTORE=1 ./android/build-apk.sh
    cp "android/build/MiDisplayBLE.apk" "$APK_OUT"
    (
      cd "$OUT_DIR"
      shasum -a 256 "MiDisplayBLE-${VERSION}.apk" > "$(basename "$APK_SUM_OUT")"
      shasum -a 256 -c "$(basename "$APK_SUM_OUT")" >/dev/null
    )
    return 0
  fi

  echo "☁️  正在查找云端 ${RELEASE_TAG} 的固定密钥签名 MiDisplayBLE-${VERSION}.apk 产物..."
  local expected_sha
  expected_sha="$(git rev-parse HEAD)"
  local run_id=""
  local attempt=0
  local max_attempts=18
  if [[ "$PUSH_TAG" != "1" ]]; then
    max_attempts=3
  fi

  while (( attempt < max_attempts )); do
    run_id="$(gh run list -R "$REPO" -w "Windows build and release" -b "$RELEASE_TAG" --limit 5 \
      --json databaseId,status,conclusion,headSha \
      --jq "[.[] | select(.headSha == \"${expected_sha}\" and .conclusion != \"cancelled\")][0].databaseId // empty" 2>/dev/null || true)"
    if [[ -n "$run_id" ]]; then
      break
    fi
    (( attempt += 1 ))
    if (( attempt < max_attempts )); then
      sleep 3
    fi
  done

  if [[ -n "$run_id" ]]; then
    echo "⏳ 已定位云端工作流 Run #${run_id}，等待 ubuntu-latest 完成 build-apk 阶段（通常约 20~30 秒）..."
    local apk_job_done=0
    for _ in {1..60}; do
      local job_state
      job_state="$(gh api "repos/${REPO}/actions/runs/${run_id}/jobs" \
        --jq '.jobs[] | select(.name == "build-apk") | "\(.status)|\(.conclusion // "")"' 2>/dev/null | head -n 1 || true)"
      if [[ "$job_state" == "completed|success" ]]; then
        apk_job_done=1
        break
      elif [[ "$job_state" == completed\|* && -n "$job_state" ]]; then
        echo "❌ 云端 Run #${run_id} 的 build-apk 阶段失败 (${job_state})，请检查: gh run view ${run_id} -R ${REPO} --log-failed" >&2
        exit 1
      fi
      sleep 4
    done

    if [[ "$apk_job_done" == "1" ]]; then
      if gh run download "$run_id" -R "$REPO" -n "release-ble-assets" -D "$STAGE_BLE_DIR" 2>/dev/null; then
        cp "$STAGE_BLE_DIR/MiDisplayBLE-${VERSION}.apk" "$APK_OUT"
        cp "$STAGE_BLE_DIR/MiDisplayBLE-${VERSION}-SHA256SUMS.txt" "$APK_SUM_OUT"
        (cd "$OUT_DIR" && shasum -a 256 -c "$(basename "$APK_SUM_OUT")" >/dev/null)
        cp "$APK_OUT" "android/build/MiDisplayBLE.apk"
        [[ -f "$STAGE_BLE_DIR/VolDirectTool.jar" ]] && cp "$STAGE_BLE_DIR/VolDirectTool.jar" "android/build/VolDirectTool.jar"
        [[ -f "$STAGE_BLE_DIR/HpdDirectTool.jar" ]] && cp "$STAGE_BLE_DIR/HpdDirectTool.jar" "android/build/HpdDirectTool.jar"
        echo "✅ 已从云端 Run #${run_id} 拉取并校验固定密钥签名 APK 与设备端 JAR"
        return 0
      fi
    fi
  fi

  # 回退：从已发布的 GitHub Release 直接下载同名签名 APK（适用于对既有 tag 重打 Mac 包或本地 --build-only 演练）
  if gh release download "$RELEASE_TAG" -R "$REPO" \
      -p "MiDisplayBLE-${VERSION}.apk" \
      -p "MiDisplayBLE-${VERSION}-SHA256SUMS.txt" \
      -D "$OUT_DIR" --clobber 2>/dev/null; then
    (cd "$OUT_DIR" && shasum -a 256 -c "$(basename "$APK_SUM_OUT")" >/dev/null)
    cp "$APK_OUT" "android/build/MiDisplayBLE.apk"
    echo "✅ 已从 GitHub Release ${RELEASE_TAG} 下载并校验固定密钥签名 MiDisplayBLE-${VERSION}.apk"
    return 0
  fi

  echo "❌ 未能获取到固定密钥签名的 MiDisplayBLE-${VERSION}.apk！" >&2
  echo "   解决办法（任选其一）：" >&2
  echo "   1. 先推送标签触发云端签名构建：./scripts/release-macos-local.sh --push-tag" >&2
  echo "   2. 或在环境变量指定本地固定密钥库：ANDROID_KEYSTORE_PATH=... ./scripts/release-macos-local.sh" >&2
  exit 1
}

# 获取并缓存 Google 官方 Darwin 通用架构 (arm64 + x86_64) adb，确保 Intel 与 Apple Silicon 用户均开箱即用
ensure_universal_adb() {
  local cache_dir="$ROOT_DIR/.cache/platform-tools-darwin"
  local cached_adb="$cache_dir/platform-tools/adb"
  if [[ -x "$cached_adb" && ! -L "$cached_adb" ]]; then
    local archs
    archs="$(lipo -archs "$cached_adb" 2>/dev/null || true)"
    if [[ " $archs " == *" arm64 "* && " $archs " == *" x86_64 "* ]]; then
      echo "$cached_adb"
      return 0
    fi
  fi

  echo "⬇️  正在下载并缓存 Google 官方通用架构 (arm64 + x86_64) Android platform-tools (adb)..." >&2
  mkdir -p "$cache_dir"
  local zip_path="$cache_dir/platform-tools-darwin.zip"
  curl -fsSL --retry 3 --retry-delay 2 \
    "https://dl.google.com/android/repository/platform-tools-latest-darwin.zip" \
    -o "$zip_path"
  unzip -q -o "$zip_path" "platform-tools/adb" -d "$cache_dir"
  chmod 755 "$cached_adb"
  local archs
  archs="$(lipo -archs "$cached_adb")"
  if [[ " $archs " != *" arm64 "* || " $archs " != *" x86_64 "* ]]; then
    echo "❌ 下载的官方 adb 不是 arm64 + x86_64 通用架构（实际: $archs）" >&2
    exit 1
  fi
  echo "$cached_adb"
}

fetch_signed_ble_assets
UNIVERSAL_ADB="$(ensure_universal_adb)"

echo "🧪 正在本机运行 macOS 单元测试 (./test.sh)..."
./test.sh

echo "🦀 正在本机运行 Rust GPUI 单元测试 (ui-gpui: cargo test --locked)..."
(cd "$ROOT_DIR/ui-gpui" && cargo test --locked)

echo "🔨 正在本机编译并签名通用架构 MiDisplay.app (./build.sh)..."
BUNDLED_ADB_PATH="$UNIVERSAL_ADB" ./build.sh

echo "🔍 正在严格校验应用包结构、内置资产与稳定代码签名（防 cdhash 退化）..."
APP_BUNDLE="$ROOT_DIR/build/MiDisplay.app"
UI_BUNDLE="$APP_BUNDLE/Contents/Helpers/MiDisplayUI.app"
GALLERY_DYLIB="$UI_BUNDLE/Contents/Frameworks/libMiDisplayGallery.dylib"

codesign --verify --strict "$GALLERY_DYLIB"
codesign --verify --deep --strict "$UI_BUNDLE"
codesign --verify --strict "$APP_BUNDLE/Contents/MacOS/midisplay-cli"
codesign --verify --deep --strict "$APP_BUNDLE"

CS_INFO="$(codesign -dvv "$APP_BUNDLE" 2>&1)"
DR_OUT="$(codesign -dr - "$APP_BUNDLE" 2>&1)"
UI_CS_INFO="$(codesign -dvv "$UI_BUNDLE" 2>&1)"
UI_DR_OUT="$(codesign -dr - "$UI_BUNDLE" 2>&1)"
echo "   App: $DR_OUT"
echo "   UI:  $UI_DR_OUT"

if [[ "$ALLOW_ADHOC" != "1" ]]; then
  if grep -Fq "Signature=adhoc" <<< "$CS_INFO"; then
    echo "❌ 检测到主包签名为 ad-hoc (-)，正式发布包严禁退化为 ad-hoc（会导致用户升级后辅助功能权限失效）！" >&2
    echo "   请先运行 ./scripts/setup-signing.sh local-cert 或确保钥匙串中存在有效 Apple Development 证书。" >&2
    exit 1
  fi
  if grep -Fq "cdhash" <<< "$DR_OUT"; then
    echo "❌ 主包 Designated Requirement 含 cdhash，升级将导致 macOS 权限丢失，已拦截发版！" >&2
    exit 1
  fi
  if grep -Fq "Signature=adhoc" <<< "$UI_CS_INFO"; then
    echo "❌ 检测到 MiDisplayUI.app 签名为 ad-hoc (-)，正式发布包严禁退化为 ad-hoc！" >&2
    exit 1
  fi
  if grep -Fq "cdhash" <<< "$UI_DR_OUT"; then
    echo "❌ MiDisplayUI.app Designated Requirement 含 cdhash，已拦截发版！" >&2
    exit 1
  fi
fi

ENGINE_INODE="$(stat -f '%i' "$APP_BUNDLE/Contents/MacOS/MiDisplay")"
CLI_INODE="$(stat -f '%i' "$APP_BUNDLE/Contents/MacOS/midisplay-cli")"
if [[ "$ENGINE_INODE" == "$CLI_INODE" ]]; then
  echo "❌ MiDisplay 与 midisplay-cli 指向同一 inode（大小写冲突覆盖），已拦截发版！" >&2
  exit 1
fi

APP_ARCHS="$(lipo -archs "$APP_BUNDLE/Contents/MacOS/MiDisplay")"
[[ " $APP_ARCHS " == *" arm64 "* && " $APP_ARCHS " == *" x86_64 "* ]] || {
  echo "❌ 主引擎不是 arm64 + x86_64 通用二进制（实际: $APP_ARCHS）" >&2
  exit 1
}

CLI_ARCHS="$(lipo -archs "$APP_BUNDLE/Contents/MacOS/midisplay-cli")"
[[ " $CLI_ARCHS " == *" arm64 "* && " $CLI_ARCHS " == *" x86_64 "* ]] || {
  echo "❌ CLI 二进制不是 arm64 + x86_64 通用二进制（实际: $CLI_ARCHS）" >&2
  exit 1
}

UI_ARCHS="$(lipo -archs "$UI_BUNDLE/Contents/MacOS/MiDisplayUI")"
[[ " $UI_ARCHS " == *" arm64 "* && " $UI_ARCHS " == *" x86_64 "* ]] || {
  echo "❌ 薄 UI 进程不是 arm64 + x86_64 通用二进制（实际: $UI_ARCHS）" >&2
  exit 1
}

GALLERY_ARCHS="$(lipo -archs "$GALLERY_DYLIB")"
[[ " $GALLERY_ARCHS " == *" arm64 "* && " $GALLERY_ARCHS " == *" x86_64 "* ]] || {
  echo "❌ libMiDisplayGallery.dylib 不是 arm64 + x86_64 通用二进制（实际: $GALLERY_ARCHS）" >&2
  exit 1
}

test -x "$APP_BUNDLE/Contents/Resources/adb"
test ! -L "$APP_BUNDLE/Contents/Resources/adb"
ADB_ARCHS="$(lipo -archs "$APP_BUNDLE/Contents/Resources/adb")"
[[ " $ADB_ARCHS " == *" arm64 "* && " $ADB_ARCHS " == *" x86_64 "* ]] || {
  echo "❌ 内置 adb 不是 arm64 + x86_64 通用二进制（实际: $ADB_ARCHS）" >&2
  exit 1
}

cmp -s "$APP_BUNDLE/Contents/Resources/MiDisplayBLE.apk" "$APK_OUT" || {
  echo "❌ 应用包内置的 MiDisplayBLE.apk 与发布签名 APK 不一致！" >&2
  exit 1
}

plutil -lint "$APP_BUNDLE/Contents/Info.plist" >/dev/null
test "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleName' "$APP_BUNDLE/Contents/Info.plist")" = "MiDisplay"
test "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$APP_BUNDLE/Contents/Info.plist")" = "com.midisplay.app"
test "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$APP_BUNDLE/Contents/Info.plist")" = "$VERSION"
test "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$APP_BUNDLE/Contents/Info.plist")" = "$VERSION"
plutil -lint "$UI_BUNDLE/Contents/Info.plist" >/dev/null
test "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$UI_BUNDLE/Contents/Info.plist")" = "com.midisplay.ui"
test "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$UI_BUNDLE/Contents/Info.plist")" = "$VERSION"
test "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$UI_BUNDLE/Contents/Info.plist")" = "$VERSION"
test -s "$APP_BUNDLE/Contents/Resources/AppIcon.icns"
test -s "$APP_BUNDLE/Contents/Resources/MtkDirectTool.jar"
test -s "$APP_BUNDLE/Contents/Resources/VolDirectTool.jar"
test -s "$APP_BUNDLE/Contents/Resources/HpdDirectTool.jar"
test -s "$APP_BUNDLE/Contents/Resources/LICENSE"
test -s "$APP_BUNDLE/Contents/Resources/THIRD_PARTY_LICENSES.md"
test ! -e "$APP_BUNDLE/Contents/Resources/NotoSansSC-400.ttf"
test ! -e "$APP_BUNDLE/Contents/Resources/NotoSansSC-OFL.txt"
test ! -e "$APP_BUNDLE/Contents/Resources/AppLogo-Mac.png"

ZIP_OUT="$OUT_DIR/MiDisplay-${VERSION}-macOS.zip"
PKG_OUT="$OUT_DIR/MiDisplay-${VERSION}-macOS.pkg"
MAC_SUM_OUT="$OUT_DIR/MiDisplay-${VERSION}-macOS-SHA256SUMS.txt"

echo "📦 正在打包 macOS .zip、免卸载覆盖安装包 .pkg 与 SHA256SUMS.txt..."
ditto -c -k --keepParent "$APP_BUNDLE" "$ZIP_OUT"
./scripts/package-pkg.sh "$APP_BUNDLE" "$PKG_OUT"
(
  cd "$OUT_DIR"
  shasum -a 256 "$(basename "$ZIP_OUT")" "$(basename "$PKG_OUT")" > "$(basename "$MAC_SUM_OUT")"
  shasum -a 256 -c "$(basename "$MAC_SUM_OUT")"
)

if [[ "$BUILD_ONLY" == "1" ]]; then
  rm -rf "$STAGE_BLE_DIR"
  echo "✅ 本地发版构建与全项校验通过（--build-only 模式，未上传 GitHub Release）："
  ls -lh "$ZIP_OUT" "$PKG_OUT" "$MAC_SUM_OUT" "$APK_OUT" "$APK_SUM_OUT"
  exit 0
fi

MACOS_NOTES_FILE="$OUT_DIR/.macos-release-notes.md"
cat > "$MACOS_NOTES_FILE" <<EOF
## 快速开始（macOS）

1. **免卸载安装 / 升级**：直接双击 \`MiDisplay-${VERSION}-macOS.pkg\` 覆盖安装（自动退出运行中的旧版、覆盖 \`/Applications/MiDisplay.app\` 并重启，**无需先卸载**）；或下载 \`MiDisplay-${VERSION}-macOS.zip\` 解压拖入「应用程序」。已安装旧版也可直接在软件 **「设置 → 通用与快捷键 → 软件更新」** 中一键原地升级（稳定代码签名不含 \`cdhash\`，升级自动保留系统授权）。
2. **开箱零弹窗（按需 JIT 授权）**：首次启动不再强制拦截 3 项系统权限——安装后即可直接通过标准 **DDC/CI** 控制任意外接显示器，且**无需任何系统权限**即可在设置中进入「校准屏幕」完成单机多屏（含 iPad Sidecar）毫米级光学标尺校准与独立工作区持久化。仅当你主动开启以下高级功能时，才会按需引导授予对应权限：
   - **辅助功能**（macOS 27 中文为「设备控制和数据访问」）：接管键盘亮度/音量键、全局快捷键或启用 Soft KVM 跨屏键鼠；
   - **本地网络**：发起局域网多机协同发现或扫描 Redmi 无线 ADB 显示器；
   - **蓝牙**：启用 Redmi 显示器 G Pro 27U 蓝牙（BLE）断网直连控制。
3. **多机协同（Soft KVM + 并行文件传输）**：支持 \`Mac ↔ Windows\`、\`Mac ↔ Mac\`、\`Windows ↔ Windows\` 局域网免硬件跨屏键鼠、双向并行拖拽/剪贴板文件传输（独立暂停/继续/取消 + 无覆盖原子落盘）与休眠唤醒拓扑防坍塌冻结。*提示：\`Mac ↔ Mac\` / \`Windows ↔ Windows\` 同构修饰键原生直通需双端同步升级至 \`v2.8.0\` 及以上版本生效。*
4. **Redmi 显示器 G Pro 27U 无线深度增强（可选）**：遥控器开启显示器「ADB 调试」后，在 MiDisplay 设置中选择外接屏并点击扫描 IP、验证「无线 ADB」，再开启「蓝牙（BLE）→ 通过 ADB 一键配置」即可部署多主机服务包（配对后断开显示器 Wi-Fi 仍可通过蓝牙独立使用）。

**首次打开被 macOS 拦截或提示「已损坏」？** 此应用未经 Apple 公证。请到 系统设置 → 隐私与安全性，在页面底部点击「仍要打开」，或在终端运行 \`xattr -cr /Applications/MiDisplay.app\` 移除下载隔离属性。

## 文件说明

- \`MiDisplay-${VERSION}-macOS.pkg\`：macOS 免卸载覆盖安装程序（推荐手动安装/升级使用）。
- \`MiDisplay-${VERSION}-macOS.zip\`：macOS 便携应用包（macOS 13 及以上，Apple Silicon 与 Intel 通用，供应用内一键更新或手动拖放使用），已内置通用 \`adb\` 与显示器端 APK，开箱即用。
- \`MiDisplayBLE-${VERSION}.apk\`：显示器端蓝牙服务（包名保持 \`com.monitorswitch.ble\`，支持旧版直接无损覆盖升级），仅在不使用 ADB、改用 U 盘手动安装时需要。
- \`*-SHA256SUMS.txt\`：校验文件。

完整说明见 [README](https://github.com/${REPO}#readme)。
EOF

echo "☁️  正在上传 macOS 产物到 GitHub Release ${RELEASE_TAG}..."
if gh release view "$RELEASE_TAG" -R "$REPO" >/dev/null 2>&1; then
  gh release upload "$RELEASE_TAG" -R "$REPO" --clobber \
    "$ZIP_OUT" "$PKG_OUT" "$MAC_SUM_OUT" "$APK_OUT" "$APK_SUM_OUT"

  EXISTING_BODY="$(gh release view "$RELEASE_TAG" -R "$REPO" --json body --jq '.body')"
  if ! grep -Fq "## 快速开始（macOS" <<< "$EXISTING_BODY"; then
    MERGED_NOTES="$OUT_DIR/.merged-release-notes.md"
    {
      cat "$MACOS_NOTES_FILE"
      echo ""
      printf '%s\n' "$EXISTING_BODY"
    } > "$MERGED_NOTES"
    gh release edit "$RELEASE_TAG" -R "$REPO" --title "MiDisplay ${VERSION}" --notes-file "$MERGED_NOTES"
  fi
else
  gh release create "$RELEASE_TAG" -R "$REPO" \
    --title "MiDisplay ${VERSION}" \
    --generate-notes \
    --notes-file "$MACOS_NOTES_FILE" \
    "$ZIP_OUT" "$PKG_OUT" "$MAC_SUM_OUT" "$APK_OUT" "$APK_SUM_OUT"
fi

rm -rf "$STAGE_BLE_DIR" "$OUT_DIR"/.macos-release-notes.md "$OUT_DIR"/.merged-release-notes.md
echo "✅ macOS 产物已上传至: https://github.com/${REPO}/releases/tag/${RELEASE_TAG}"

if [[ "$WAIT_WINDOWS" == "1" ]]; then
  EXPECTED_SHA="$(git rev-parse HEAD)"
  WIN_RUN_ID="$(gh run list -R "$REPO" -w "Windows build and release" -b "$RELEASE_TAG" --limit 5 \
    --json databaseId,conclusion,headSha \
    --jq "[.[] | select(.headSha == \"${EXPECTED_SHA}\" and .conclusion != \"cancelled\")][0].databaseId // empty" 2>/dev/null || true)"
  if [[ -n "$WIN_RUN_ID" ]]; then
    echo "⏳ 正在等待云端 Windows 构建并合流上传完成 (Run #${WIN_RUN_ID})..."
    gh run watch "$WIN_RUN_ID" -R "$REPO" --exit-status
  fi
  echo "🧹 正在检查并清理旧版 GitHub Release（仅保留 ${RELEASE_TAG}，保留全部 Git Tag）..."
  ./scripts/prune-old-releases.sh --repo "$REPO" "$RELEASE_TAG"
  echo "🎉 双端全量发布产物核验如下："
  gh release view "$RELEASE_TAG" -R "$REPO" --json url,assets \
    --jq '"Release: \(.url)\n" + (.assets | map("  - \(.name) (\(.size) bytes)") | join("\n"))'
else
  ./scripts/prune-old-releases.sh --repo "$REPO" "$RELEASE_TAG"
  echo "💡 云端 Windows 安装包构建完成后将自动追加至同一 Release，并在双端资产齐备后自动清理旧版 Release（查看进度: gh run list -R ${REPO} -w 'Windows build and release' -b ${RELEASE_TAG}）。"
fi
