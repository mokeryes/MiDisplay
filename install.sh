#!/bin/zsh
# 构建并免卸载原子覆盖安装 MiDisplay.app 到 /Applications（保留配置与稳定签名权限），然后启动
set -euo pipefail
cd "$(dirname "$0")"

APP_NAME="MiDisplay.app"
SRC="build/$APP_NAME"
DEST="/Applications/$APP_NAME"
LEGACY_DEST="/Applications/MonitorSwitch.app"

# 始终重新构建，避免 build/ 里残留旧产物时跳过更新
./build.sh

# 优雅通知正在运行的实例退出（先停薄 UI 再停引擎以恢复软关闭显示器）
pkill -TERM -x MiDisplayUI 2>/dev/null || true
pkill -TERM -x MiDisplay 2>/dev/null || true
pkill -TERM -x MonitorSwitch 2>/dev/null || true

# 轮询等待旧进程真正退出（最长 5 秒）
for _ in {1..25}; do
  if ! pgrep -x MiDisplay >/dev/null 2>&1 && ! pgrep -x MiDisplayUI >/dev/null 2>&1 && ! pgrep -x MonitorSwitch >/dev/null 2>&1; then
    break
  fi
  sleep 0.2
done

# 若超时仍未退出则补发一次 SIGKILL 避免文件占用
if pgrep -x MiDisplayUI >/dev/null 2>&1; then
  pkill -KILL -x MiDisplayUI 2>/dev/null || true
fi
if pgrep -x MiDisplay >/dev/null 2>&1; then
  pkill -KILL -x MiDisplay 2>/dev/null || true
  sleep 0.2
fi

# 同卷暂存 + 原子替换（失败自动回滚，无需用户先卸载旧软件）
STAGING="/Applications/.MiDisplay.app.staging.$$"
BACKUP="/Applications/.MiDisplay.app.backup.$$"
safe_remove_path() {
  local target="$1"
  [[ -e "$target" || -L "$target" ]] || return 0
  if rm -rf "$target" 2>/dev/null; then
    return 0
  fi
  if sudo -n rm -rf "$target" 2>/dev/null; then
    return 0
  fi
  echo "⚠️ 无法自动清理旧路径（可能由 root 拥有）：$target（不影响新版运行，可稍后手动执行 sudo rm -rf \"$target\"）" >&2
  return 0
}
cleanup() {
  rm -rf "$STAGING"
}
trap cleanup EXIT

rm -rf "$STAGING"
safe_remove_path "$BACKUP"
ditto "$SRC" "$STAGING"
xattr -dr com.apple.quarantine "$STAGING" 2>/dev/null || true

if [[ -e "$DEST" ]]; then
  mv "$DEST" "$BACKUP"
fi

if mv "$STAGING" "$DEST"; then
  safe_remove_path "$BACKUP"
  safe_remove_path "$LEGACY_DEST"
else
  echo "❌ 覆盖安装失败，正在自动回滚旧版本…" >&2
  if [[ -e "$BACKUP" ]]; then
    mv "$BACKUP" "$DEST"
  fi
  exit 1
fi

# 若开启了开机自启（SMAppService），launchd 可能在 mv 窗口内从已删除的 .backup inode 抢跑拉起实例导致 TCC -67068；
# 替换落盘后清理任何抢跑进程，确保最终实例 100% 从新 /Applications/MiDisplay.app 启动。
if pgrep -x MiDisplay >/dev/null 2>&1; then
  pkill -TERM -x MiDisplay 2>/dev/null || true
  for _ in {1..15}; do
    pgrep -x MiDisplay >/dev/null 2>&1 || break
    sleep 0.1
  done
fi

open "$DEST"

# 按 §1.2.1 优先级免提权安装/更新 midisplay CLI 软链
if [[ -x "$DEST/Contents/MacOS/midisplay-cli" ]]; then
  "$DEST/Contents/MacOS/midisplay-cli" daemon install-cli >/dev/null 2>&1 || true
fi

if codesign -dr - "$DEST" 2>&1 | grep -Fq 'cdhash'; then
  echo "⚠️ 已覆盖安装并启动: $DEST（当前为 ad-hoc 签名；运行 ./scripts/setup-signing.sh local-cert 后可永久免重授权）"
else
  echo "✅ 已免卸载覆盖安装并启动: $DEST（稳定签名，macOS 系统权限将自动保留）"
fi
