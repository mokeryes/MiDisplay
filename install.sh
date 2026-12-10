#!/bin/zsh
# 构建并安装 MiDisplay.app 到 /Applications（自动清理旧版 MonitorSwitch.app），然后启动
set -euo pipefail
cd "$(dirname "$0")"

APP_NAME="MiDisplay.app"
SRC="build/$APP_NAME"
DEST="/Applications/$APP_NAME"
LEGACY_DEST="/Applications/MonitorSwitch.app"

# 始终重新构建，避免 build/ 里残留旧产物时跳过更新
./build.sh

pkill -x MiDisplay 2>/dev/null || true
pkill -x MonitorSwitch 2>/dev/null || true
sleep 1

# 清理旧品牌应用并覆盖安装新版本（已运行实例先退场，避免两份同时挂菜单栏）
rm -rf "$LEGACY_DEST" "$DEST"
ditto "$SRC" "$DEST"

open "$DEST"
echo "✅ 已安装并启动: $DEST"
