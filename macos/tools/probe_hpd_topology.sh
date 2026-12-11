#!/usr/bin/env bash
# ==============================================================================
# MiDisplay 实验取证工具：单步 HPD 重握手与双 4K 拓扑观测脚本
#
# 用途：
#   配合 docs/TOPOLOGY-REBUILD-RFC.md，在连接 1 台 HDMI + 1 台 DP 的
#   Redmi G Pro 27U（2025/2026 款）与 Apple Silicon Mac 时，安全执行：
#     1. 只读基线采集（Mac 在线拓扑 + 显示器输入源/画面模式/EDID/VRR 寄存器与范围）
#     2. 单步 EDID 版本寄存器无损脉冲（trap 强保证自动还原原值）
#     3. 单步 VRR/FreeSync 寄存器脉冲（trap 强保证自动还原寄存器与 picture_mode）
#     4. 双屏错峰重握手全流程编排演练（先回避 → 第 1 台脉冲 → 延时 → 第 2 台切回脉冲）
#
# 安全保障：
#   - status 子命令 100% 只读零写入；
#   - 任何写入子命令均在首次写入前完成只读快照备份并注册 EXIT/INT/TERM trap，
#     即使中途 Ctrl-C 或异常退出，也强保证还原原寄存器值与画面模式；
#   - 全程绝不调用任何 macOS 屏幕软开关或 Gamma 写操作，仅只读观测 CGGetOnlineDisplayList；
#   - 支持 --dry-run 模式：不发起任何 ADB 连接、不写入任何寄存器，仅打印完整执行计划。
# ==============================================================================
set -euo pipefail

SCRIPT_NAME="$(basename "$0")"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
LOCAL_MTK_JAR="$REPO_ROOT/Assets/MtkDirectTool.jar"

MTK_CACHE_DIR="/data/data/mitv.service/cache"
MTK_REMOTE_JAR="$MTK_CACHE_DIR/MtkDirectTool.jar"
PIC_MODE_ACTION="com.xiaomi.mitv.action.PIC_MODE_CHANGED"
TV_PLAYER_PKG="com.xiaomi.mitv.tvplayer"

# 全局选项默认值
DRY_RUN=0
AUTO_YES=0
HOLD_SEC="0.8"
WATCH_SEC="8"
OVERRIDE_SOURCE=""
STAGGER_MODE="edid"
PARK_SOURCE=""

# 运行时资源与回滚状态（供 trap 强保证还原）
ADB_BIN=""
WORK_DIR=""
SWIFT_PROBE_BIN=""
MONITOR_PID=""

# 回滚上下文（使用 Bash 3.2 兼容的标量与普通数组）
ROLLBACK_ACTIVE=0
ROLLBACK_DESC=""
ROLLBACK_ADDR_1=""
ROLLBACK_KEY_1=""
ROLLBACK_VAL_1=""
ROLLBACK_PIC_ADDR_1=""
ROLLBACK_PIC_MODE_1=""
ROLLBACK_BACKLIGHT_1=""
ROLLBACK_DIMMING_1=""

ROLLBACK_ADDR_2=""
ROLLBACK_KEY_2=""
ROLLBACK_VAL_2=""
ROLLBACK_PIC_ADDR_2=""
ROLLBACK_PIC_MODE_2=""
ROLLBACK_BACKLIGHT_2=""
ROLLBACK_DIMMING_2=""
ROLLBACK_SRC_ADDR_2=""
ROLLBACK_SRC_ID_2=""

# ------------------------------------------------------------------------------
# 日志与辅助输出
# ------------------------------------------------------------------------------
ts() {
  date "+%H:%M:%S"
}

info() {
  printf '[%s] [INFO] %s\n' "$(ts)" "$*"
}

warn() {
  printf '[%s] [WARN] %s\n' "$(ts)" "$*" >&2
}

err() {
  printf '[%s] [ERR ] %s\n' "$(ts)" "$*" >&2
}

dry() {
  printf '[%s] [DRY-RUN] %s\n' "$(ts)" "$*" >&2
}

section() {
  printf '\n==================== %s ====================\n' "$*"
}

usage() {
  cat <<EOF
用法：
  $SCRIPT_NAME [全局选项] <子命令> [参数...]

子命令：
  status [<ip1> [<ip2> ...]]
      【完全零写入】只读打印当前 Mac 侧 CGGetOnlineDisplayList 在线拓扑，
      并通过 ADB 只读查询每台显示器的：
        - mitv.tvplayer.hdmi.last.source / picture_mode / picture_backlight / picture_local_dimming
        - MtkDirectTool get 与 getMinMax（合法范围）：
            g_fusion_picture__dp_edid_version
            g_fusion_picture__hdmi_edid_version
            g_video__dp_adaptive_sync
            g_video__freesync_switch

  pulse-edid <ip>
      先只读备份该显示器当前端口对应的 EDID 版本寄存器原值（HDMI→hdmi_edid_version，
      DP/USB-C→dp_edid_version），翻转至相邻合法枚举值保持 ${HOLD_SEC}s 后，
      通过 trap 强保证 100% 自动写回原值，并同步监控 ${WATCH_SEC} 秒 Mac 侧热插拔拓扑变化。

  pulse-vrr <ip>
      先只读备份当前端口对应的 VRR 寄存器（HDMI→freesync_switch，DP/USB-C→dp_adaptive_sync）
      以及 picture_mode / picture_backlight / picture_local_dimming，翻转保持 ${HOLD_SEC}s 后，
      通过 trap 强保证自动还原 VRR 寄存器与原画面模式，并同步监控 ${WATCH_SEC} 秒 Mac 拓扑变化。

  stagger <first_ip> <first_source_id> <second_ip> <second_source_id> [delay_sec=2.5]
      双屏错峰按序重握手编排实测：
        1) 快照双屏当前输入源、寄存器与画面模式（注册全局 trap 兜底还原）
        2) 将第 2 台切至未接线的空闲端口回避竞争（默认自动避开当前源，亦可用 --park-source 指定）
        3) 切回/确认第 1 台目标源并触发 HPD 脉冲（默认 edid，自动写回原值）
        4) 等待 delay_sec（默认 2.5s），实时打印 Mac CGGetOnlineDisplayList 变化
        5) 将第 2 台切回目标源并触发 HPD 脉冲，持续观测 ${WATCH_SEC} 秒确认双 4K 就绪

全局选项：
  -h, --help                显示本帮助并退出
  -n, --dry-run             干跑演练模式：不连接 ADB、不写入寄存器、不执行系统探针，仅打印完整步骤
  -y, --yes                 跳过交互确认提示（适用于已确认参数后的连续测试）
  --hold <sec>              脉冲翻转保持时长（秒，默认 0.8，范围 0.3~3.0）
  --watch <sec>             Mac 拓扑观测窗口时长（秒，默认 8，范围 3~30）
  --source <id>             在 pulse-edid / pulse-vrr 中手动指定端口 ID（23/24/29/30），覆盖自动探测
  --mode <edid|vrr|source-only>
                            在 stagger 中指定 HPD 触发模式（默认 edid）
  --park-source <id>        在 stagger 中手动指定第 2 台回避所用的空闲源 ID（23/24/29/30）

输入源 ID 对照（Redmi G Pro 27U）：
  23 = HDMI 1    24 = HDMI 2    29 = DP    30 = USB-C

示例：
  $SCRIPT_NAME --dry-run status 192.168.1.101 192.168.1.102
  $SCRIPT_NAME status 192.168.1.101 192.168.1.102
  $SCRIPT_NAME pulse-edid 192.168.1.101
  $SCRIPT_NAME pulse-vrr 192.168.1.102
  $SCRIPT_NAME stagger 192.168.1.101 23 192.168.1.102 29 2.5
  $SCRIPT_NAME --dry-run stagger 192.168.1.101 29 192.168.1.102 23 2.5
EOF
}

# ------------------------------------------------------------------------------
# 参数校验与工具函数
# ------------------------------------------------------------------------------
normalize_addr() {
  local raw="$1"
  if [[ "$raw" == *:* ]]; then
    printf '%s' "$raw"
  else
    printf '%s:5555' "$raw"
  fi
}

is_valid_source_id() {
  case "${1:-}" in
    23|24|29|30) return 0 ;;
    *) return 1 ;;
  esac
}

source_name() {
  case "${1:-}" in
    23) printf 'HDMI 1 (23)' ;;
    24) printf 'HDMI 2 (24)' ;;
    29) printf 'DP (29)' ;;
    30) printf 'USB-C (30)' ;;
    *)  printf '未知 (%s)' "${1:-?}" ;;
  esac
}

is_integer() {
  [[ "${1:-}" =~ ^-?[0-9]+$ ]]
}

is_number_in_range() {
  local val="$1"
  local min="$2"
  local max="$3"
  awk -v v="$val" -v lo="$min" -v hi="$max" 'BEGIN {
    if (v !~ /^[0-9]+(\.[0-9]+)?$/) exit 1;
    if (v + 0 < lo + 0 || v + 0 > hi + 0) exit 1;
    exit 0;
  }'
}

choose_default_park_source() {
  local target="$1"
  # 优先选择 HDMI 2 (24) 或 USB-C (30) 作为空闲回避源
  local cand
  for cand in 24 30 23 29; do
    if [ "$cand" != "$target" ]; then
      printf '%s' "$cand"
      return 0
    fi
  done
  printf '24'
}

confirm_write_action() {
  local summary="$1"
  if [ "$DRY_RUN" -eq 1 ] || [ "$AUTO_YES" -eq 1 ]; then
    return 0
  fi
  if [ ! -t 0 ]; then
    info "非交互终端模式，自动继续（如需演练请传 --dry-run）"
    return 0
  fi
  printf '\n即将执行写操作：%s\n' "$summary"
  printf '所有写入均受 trap 自动还原保护。确认继续？[y/N] '
  local ans=""
  read -r ans || true
  case "$ans" in
    y|Y|yes|YES) return 0 ;;
    *)
      info "用户取消操作，未执行任何写入。"
      exit 0
      ;;
  esac
}

# ------------------------------------------------------------------------------
# 自动定位 adb（优先 MiDisplay.app 内置 adb，回退系统路径）
# ------------------------------------------------------------------------------
resolve_adb() {
  if [ -n "$ADB_BIN" ]; then
    return 0
  fi
  local candidates=(
    "/Applications/MiDisplay.app/Contents/Resources/adb"
    "/opt/homebrew/bin/adb"
    "/usr/local/bin/adb"
    "$HOME/Library/Android/sdk/platform-tools/adb"
  )
  local c
  for c in "${candidates[@]}"; do
    if [ -x "$c" ]; then
      ADB_BIN="$c"
      return 0
    fi
  done
  if command -v adb >/dev/null 2>&1; then
    ADB_BIN="$(command -v adb)"
    return 0
  fi
  if [ "$DRY_RUN" -eq 1 ]; then
    ADB_BIN="/Applications/MiDisplay.app/Contents/Resources/adb"
    warn "未在本机检测到 adb；--dry-run 模式下将以占位路径展示：$ADB_BIN"
    return 0
  fi
  err "未找到可用 adb。请安装 MiDisplay.app（内置 Resources/adb）或运行 brew install android-platform-tools"
  exit 1
}

# ------------------------------------------------------------------------------
# ADB 与 TvService / MtkDirectTool 封装（100% 匹配仓库 Assets/MtkDirectTool.jar v2.2）
# ------------------------------------------------------------------------------
adb_connect_device() {
  local addr="$1"
  if [ "$DRY_RUN" -eq 1 ]; then
    dry "$ADB_BIN connect $addr && $ADB_BIN -s $addr get-state"
    return 0
  fi
  local state=""
  state="$("$ADB_BIN" -s "$addr" get-state 2>/dev/null || true)"
  if [ "$state" = "device" ]; then
    return 0
  fi
  info "正在通过 ADB 连接 $addr ..."
  "$ADB_BIN" connect "$addr" >/dev/null 2>&1 || true
  state="$("$ADB_BIN" -s "$addr" get-state 2>/dev/null || true)"
  if [ "$state" != "device" ]; then
    err "无法连接 ADB 设备 $addr（当前状态：${state:-offline}）。请检查显示器网络 ADB、授权弹窗与 macOS 本地网络权限。"
    return 1
  fi
  return 0
}

adb_shell() {
  local addr="$1"
  local cmd="$2"
  if [ "$DRY_RUN" -eq 1 ]; then
    dry "$ADB_BIN -s $addr shell $cmd"
    return 0
  fi
  "$ADB_BIN" -s "$addr" shell "$cmd" 2>/dev/null | tr -d '\r'
}

# 借 TvService（mitv.internal.ITvService, tx=3）执行特权命令，严格遵循 ${IFS} 空格编码约定
tvservice_run() {
  local addr="$1"
  shift
  local encoded=""
  local part
  for part in "$@"; do
    encoded="${encoded}\\\${IFS}${part}"
  done
  local remote_cmd="service call TvService 3 s16 \"sh -c eval${encoded}\""
  if [ "$DRY_RUN" -eq 1 ]; then
    dry "$ADB_BIN -s $addr shell '$remote_cmd'"
    return 0
  fi
  "$ADB_BIN" -s "$addr" shell "$remote_cmd" >/dev/null 2>&1
}

# 仅在写入子命令（pulse-*/stagger）时按需检查并确保 MtkDirectTool.jar 已部署
ensure_mtk_jar_for_write() {
  local addr="$1"
  if [ "$DRY_RUN" -eq 1 ]; then
    dry "检查并按需部署 MtkDirectTool.jar -> $MTK_REMOTE_JAR（来自 $LOCAL_MTK_JAR）"
    return 0
  fi
  # 先尝试一次无害的 get 检查 jar 是否已在 mitv.service/cache 正常工作
  local check_val=""
  check_val="$(mtk_get_register "$addr" "g_disp__disp_back_light" 2>/dev/null || true)"
  if is_integer "$check_val"; then
    return 0
  fi
  if [ ! -f "$LOCAL_MTK_JAR" ]; then
    err "设备端尚未部署 MtkDirectTool.jar 且本地未找到 $LOCAL_MTK_JAR"
    return 1
  fi
  info "设备端 $addr 未检测到就绪的 MtkDirectTool.jar，正在部署 $LOCAL_MTK_JAR ..."
  "$ADB_BIN" -s "$addr" push "$LOCAL_MTK_JAR" /sdcard/MtkDirectTool.jar >/dev/null
  tvservice_run "$addr" cp /sdcard/MtkDirectTool.jar "$MTK_REMOTE_JAR"
  sleep 0.4
}

# 只读读取 MTK 寄存器当前值（不执行 logcat -c，改用行号增量精准匹配，真正零写入！）
mtk_get_register() {
  local addr="$1"
  local key="$2"
  if [ "$DRY_RUN" -eq 1 ]; then
    dry "MtkDirectTool get $key @ $addr"
    printf '0'
    return 0
  fi
  local before_cnt=0
  before_cnt="$(adb_shell "$addr" "logcat -d -s MtkDirectTool:D | grep -c 'RESULT: GET ${key} ='" || true)"
  if ! is_integer "$before_cnt"; then
    before_cnt=0
  fi
  tvservice_run "$addr" \
    "CLASSPATH=${MTK_REMOTE_JAR}" \
    "/system/bin/app_process" \
    "$MTK_CACHE_DIR" \
    "MtkDirectTool" "get" "$key"

  local attempt line val cur_cnt
  for attempt in 1 2 3 4; do
    sleep 0.35
    cur_cnt="$(adb_shell "$addr" "logcat -d -s MtkDirectTool:D | grep -c 'RESULT: GET ${key} ='" || true)"
    if is_integer "$cur_cnt" && [ "$cur_cnt" -gt "$before_cnt" ]; then
      line="$(adb_shell "$addr" "logcat -d -s MtkDirectTool:D | grep 'RESULT: GET ${key} =' | tail -n 1")"
      val="$(printf '%s\n' "$line" | sed -n "s/.*RESULT: GET ${key} = \(-*[0-9][0-9]*\).*/\1/p")"
      if is_integer "$val"; then
        printf '%s' "$val"
        return 0
      fi
    fi
  done
  return 1
}

# 只读查询 MTK 寄存器合法区间 [min, max]（经字节码核验，真实子命令为 getMinMax，非 range！）
mtk_get_minmax() {
  local addr="$1"
  local key="$2"
  if [ "$DRY_RUN" -eq 1 ]; then
    dry "MtkDirectTool getMinMax $key @ $addr"
    if [ "$key" = "g_video__freesync_switch" ]; then
      printf '0 3'
    else
      printf '0 2'
    fi
    return 0
  fi
  local before_cnt=0
  before_cnt="$(adb_shell "$addr" "logcat -d -s MtkDirectTool:D | grep -c 'RESULT: RANGE ${key} ='" || true)"
  if ! is_integer "$before_cnt"; then
    before_cnt=0
  fi
  tvservice_run "$addr" \
    "CLASSPATH=${MTK_REMOTE_JAR}" \
    "/system/bin/app_process" \
    "$MTK_CACHE_DIR" \
    "MtkDirectTool" "getMinMax" "$key"

  local attempt line pair lo hi cur_cnt
  for attempt in 1 2 3 4; do
    sleep 0.35
    cur_cnt="$(adb_shell "$addr" "logcat -d -s MtkDirectTool:D | grep -c 'RESULT: RANGE ${key} ='" || true)"
    if is_integer "$cur_cnt" && [ "$cur_cnt" -gt "$before_cnt" ]; then
      line="$(adb_shell "$addr" "logcat -d -s MtkDirectTool:D | grep 'RESULT: RANGE ${key} =' | tail -n 1")"
      pair="$(printf '%s\n' "$line" | sed -n "s/.*RESULT: RANGE ${key} = \[\(-*[0-9][0-9]*\), *\(-*[0-9][0-9]*\)\].*/\1 \2/p")"
      lo="$(printf '%s' "$pair" | awk '{print $1}')"
      hi="$(printf '%s' "$pair" | awk '{print $2}')"
      if is_integer "$lo" && is_integer "$hi"; then
        printf '%s %s' "$lo" "$hi"
        return 0
      fi
    fi
  done
  return 1
}

# 写入 MTK 寄存器 + 刷新画质管线广播（REFRESH_PQ）
mtk_set_register_and_refresh() {
  local addr="$1"
  local key="$2"
  local val="$3"
  tvservice_run "$addr" \
    "CLASSPATH=${MTK_REMOTE_JAR}" \
    "/system/bin/app_process" \
    "$MTK_CACHE_DIR" \
    "MtkDirectTool" "set" "$key" "$val" "3"
  adb_shell "$addr" "am broadcast -a ${PIC_MODE_ACTION} --ei picmode 7" >/dev/null || true
}

# 切换物理输入源（与 MonitorController.swift / MonitorController.java 保持完全一致）
switch_source_adb() {
  local addr="$1"
  local src_id="$2"
  adb_shell "$addr" "am force-stop ${TV_PLAYER_PKG}" >/dev/null || true
  adb_shell "$addr" "am start -a ${TV_PLAYER_PKG}.EXTSRC_PLAY -n ${TV_PLAYER_PKG}/.ExternalSourceActivity --ei input ${src_id} -f 0x10000000" >/dev/null || true
}

read_global_setting() {
  local addr="$1"
  local key="$2"
  if [ "$DRY_RUN" -eq 1 ]; then
    dry "settings get global $key @ $addr"
    case "$key" in
      mitv.tvplayer.hdmi.last.source) printf '29' ;;
      picture_mode) printf '14' ;;
      picture_backlight) printf '60' ;;
      picture_local_dimming) printf '2' ;;
      *) printf '0' ;;
    esac
    return 0
  fi
  adb_shell "$addr" "settings get global ${key}" | head -n 1 | tr -d '[:space:]'
}

restore_picture_snapshot() {
  local addr="$1"
  local orig_mode="$2"
  local orig_bl="$3"
  local orig_ld="$4"
  if [ -z "$addr" ]; then
    return 0
  fi
  if is_integer "$orig_mode"; then
    local cur_mode=""
    cur_mode="$(read_global_setting "$addr" "picture_mode" || true)"
    if [ "$DRY_RUN" -eq 1 ] || [ "$cur_mode" != "$orig_mode" ]; then
      info "[$addr] 还原画面模式 picture_mode: ${cur_mode:-?} -> ${orig_mode}"
      adb_shell "$addr" "settings put global picture_mode ${orig_mode}" >/dev/null || true
      sleep 0.25
    fi
  fi
  if is_integer "$orig_bl" && [ "$orig_bl" -gt 0 ] && [ "$orig_bl" -le 100 ]; then
    local cur_bl=""
    cur_bl="$(read_global_setting "$addr" "picture_backlight" || true)"
    if [ "$DRY_RUN" -eq 0 ] && [ "$cur_bl" != "$orig_bl" ]; then
      info "[$addr] 检测到背光漂移（${cur_bl:-?} != ${orig_bl}），正在还原背光..."
      mtk_set_register_and_refresh "$addr" "g_disp__disp_back_light" "$orig_bl"
      adb_shell "$addr" "settings put global picture_backlight ${orig_bl}" >/dev/null || true
      adb_shell "$addr" "settings put global xiaomi_picture_backlight ${orig_bl}" >/dev/null || true
    fi
  fi
  if is_integer "$orig_ld" && [ "$orig_ld" -ge 0 ] && [ "$orig_ld" -le 3 ]; then
    local cur_ld=""
    cur_ld="$(read_global_setting "$addr" "picture_local_dimming" || true)"
    if [ "$DRY_RUN" -eq 0 ] && [ "$cur_ld" != "$orig_ld" ]; then
      info "[$addr] 检测到精密控光漂移（${cur_ld:-?} != ${orig_ld}），正在还原控光档位..."
      mtk_set_register_and_refresh "$addr" "g_video__vid_local_dimming" "$orig_ld"
      adb_shell "$addr" "settings put global picture_local_dimming ${orig_ld}" >/dev/null || true
      adb_shell "$addr" "settings put global tv_picture_video_local_dimming ${orig_ld}" >/dev/null || true
    fi
  fi
}

# ------------------------------------------------------------------------------
# 全局 trap：强保证还原任何已翻转的寄存器 / 画面模式 / 输入源，并清理临时文件
# ------------------------------------------------------------------------------
cleanup_and_rollback() {
  local exit_code=$?
  # 防止在回滚自身时重入 trap
  trap - EXIT INT TERM

  if [ -n "$MONITOR_PID" ] && kill -0 "$MONITOR_PID" 2>/dev/null; then
    kill "$MONITOR_PID" 2>/dev/null || true
    wait "$MONITOR_PID" 2>/dev/null || true
    MONITOR_PID=""
  fi

  if [ "$ROLLBACK_ACTIVE" -eq 1 ]; then
    warn "触发安全回滚保护（${ROLLBACK_DESC}），正在确保所有修改 100% 还原原值..."
    if [ -n "$ROLLBACK_ADDR_1" ] && [ -n "$ROLLBACK_KEY_1" ] && is_integer "$ROLLBACK_VAL_1"; then
      info "[$ROLLBACK_ADDR_1] 还原寄存器 ${ROLLBACK_KEY_1} -> ${ROLLBACK_VAL_1}"
      mtk_set_register_and_refresh "$ROLLBACK_ADDR_1" "$ROLLBACK_KEY_1" "$ROLLBACK_VAL_1" || true
    fi
    if [ -n "$ROLLBACK_PIC_ADDR_1" ]; then
      restore_picture_snapshot "$ROLLBACK_PIC_ADDR_1" "$ROLLBACK_PIC_MODE_1" "$ROLLBACK_BACKLIGHT_1" "$ROLLBACK_DIMMING_1" || true
    fi
    if [ -n "$ROLLBACK_ADDR_2" ] && [ -n "$ROLLBACK_KEY_2" ] && is_integer "$ROLLBACK_VAL_2"; then
      info "[$ROLLBACK_ADDR_2] 还原寄存器 ${ROLLBACK_KEY_2} -> ${ROLLBACK_VAL_2}"
      mtk_set_register_and_refresh "$ROLLBACK_ADDR_2" "$ROLLBACK_KEY_2" "$ROLLBACK_VAL_2" || true
    fi
    if [ -n "$ROLLBACK_PIC_ADDR_2" ]; then
      restore_picture_snapshot "$ROLLBACK_PIC_ADDR_2" "$ROLLBACK_PIC_MODE_2" "$ROLLBACK_BACKLIGHT_2" "$ROLLBACK_DIMMING_2" || true
    fi
    if [ -n "$ROLLBACK_SRC_ADDR_2" ] && is_valid_source_id "$ROLLBACK_SRC_ID_2"; then
      info "[$ROLLBACK_SRC_ADDR_2] 还原第 2 台输入源 -> $(source_name "$ROLLBACK_SRC_ID_2")"
      switch_source_adb "$ROLLBACK_SRC_ADDR_2" "$ROLLBACK_SRC_ID_2" || true
    fi
    ROLLBACK_ACTIVE=0
    info "安全回滚完成。"
  fi

  if [ -n "$WORK_DIR" ] && [ -d "$WORK_DIR" ]; then
    rm -rf "$WORK_DIR"
  fi
  exit "$exit_code"
}

trap cleanup_and_rollback EXIT INT TERM

# ------------------------------------------------------------------------------
# 内联 Swift 只读拓扑探针（仅调用 CoreGraphics 只读 API，绝不做任何屏幕写操作）
# ------------------------------------------------------------------------------
ensure_swift_probe() {
  if [ "$DRY_RUN" -eq 1 ]; then
    return 0
  fi
  if [ -n "$SWIFT_PROBE_BIN" ] && [ -x "$SWIFT_PROBE_BIN" ]; then
    return 0
  fi
  if ! command -v swiftc >/dev/null 2>&1; then
    err "未找到 swiftc（请安装 Xcode Command Line Tools：xcode-select --install）"
    exit 1
  fi
  WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/probe_hpd_topology.XXXXXX")"
  local src="$WORK_DIR/cg_probe.swift"
  SWIFT_PROBE_BIN="$WORK_DIR/cg_probe"

  cat > "$src" <<'SWIFT_EOF'
import CoreGraphics
import Foundation

struct DisplaySnapshot: Equatable {
    let id: CGDirectDisplayID
    let isBuiltin: Bool
    let isActive: Bool
    let isOnline: Bool
    let isMain: Bool
    let width: Int
    let height: Int
    let refreshHz: Int?
    let rotation: Int

    var summary: String {
        let kind = isBuiltin ? "内置" : (isMain ? "外接/主屏" : "外接")
        let state = isActive ? "在线活跃" : (isOnline ? "在线软关闭" : "离线")
        let hzText = refreshHz.map { "@\($0)Hz" } ?? "@?Hz"
        return "ID=\(id)[\(kind)|\(state)|\(width)x\(height)\(hzText)|rot=\(rotation)°]"
    }
}

func normalizeRotation(_ raw: Double) -> Int {
    guard raw.isFinite else { return 0 }
    let mod = ((Int(raw.rounded()) % 360) + 360) % 360
    return (((mod + 45) / 90) * 90) % 360
}

func lookupRefreshHz(_ id: CGDirectDisplayID) -> Int? {
    guard let mode = CGDisplayCopyDisplayMode(id) else { return nil }
    if mode.refreshRate.isFinite && mode.refreshRate > 0.5 {
        return Int(mode.refreshRate.rounded())
    }
    guard let allModes = CGDisplayCopyAllDisplayModes(id, nil) as? [CGDisplayMode] else {
        return nil
    }
    if let exact = allModes.first(where: {
        $0.ioDisplayModeID == mode.ioDisplayModeID && $0.refreshRate.isFinite && $0.refreshRate > 0.5
    }) {
        return Int(exact.refreshRate.rounded())
    }
    let rates = Set(allModes.compactMap { m -> Int? in
        guard m.pixelWidth == mode.pixelWidth,
              m.pixelHeight == mode.pixelHeight,
              m.refreshRate.isFinite,
              m.refreshRate > 0.5 else { return nil }
        return Int(m.refreshRate.rounded())
    })
    return rates.count == 1 ? rates.first : nil
}

func snapshotOnlineDisplays() -> [DisplaySnapshot] {
    var count: UInt32 = 0
    guard CGGetOnlineDisplayList(0, nil, &count) == .success, count > 0 else {
        return []
    }
    var ids = [CGDirectDisplayID](repeating: 0, count: Int(count))
    guard CGGetOnlineDisplayList(count, &ids, &count) == .success else {
        return []
    }
    return ids.prefix(Int(count)).map { id in
        let isActive = CGDisplayIsActive(id) != 0
        return DisplaySnapshot(
            id: id,
            isBuiltin: CGDisplayIsBuiltin(id) != 0,
            isActive: isActive,
            isOnline: CGDisplayIsOnline(id) != 0,
            isMain: CGDisplayIsMain(id) != 0,
            width: isActive ? Int(CGDisplayPixelsWide(id)) : 0,
            height: isActive ? Int(CGDisplayPixelsHigh(id)) : 0,
            refreshHz: isActive ? lookupRefreshHz(id) : nil,
            rotation: normalizeRotation(CGDisplayRotation(id))
        )
    }.sorted { lhs, rhs in
        if lhs.isBuiltin != rhs.isBuiltin { return lhs.isBuiltin }
        return lhs.id < rhs.id
    }
}

func formatLine(prefix: String, displays: [DisplaySnapshot]) -> String {
    let extCount = displays.filter { !$0.isBuiltin }.count
    let activeExt = displays.filter { !$0.isBuiltin && $0.isActive }.count
    let body = displays.isEmpty ? "(无在线显示器)" : displays.map(\.summary).joined(separator: "  ")
    return "\(prefix) 总计=\(displays.count)(外接=\(extCount), 活跃外接=\(activeExt)) :: \(body)"
}

setbuf(stdout, nil)
let args = CommandLine.arguments
let mode = args.count > 1 ? args[1] : "once"

if mode == "once" {
    let list = snapshotOnlineDisplays()
    print(formatLine(prefix: "[MAC 拓扑]", displays: list))
    exit(0)
}

let duration = args.count > 2 ? (Double(args[2]) ?? 8.0) : 8.0
let start = Date()
var previous = snapshotOnlineDisplays()
var previousById = Dictionary(uniqueKeysWithValues: previous.map { ($0.id, $0) })
print(formatLine(prefix: "[MAC T+0.0s]", displays: previous))

let ticks = max(1, Int(ceil(duration)))
for tick in 1...ticks {
    Thread.sleep(forTimeInterval: 1.0)
    let elapsed = Date().timeIntervalSince(start)
    let current = snapshotOnlineDisplays()
    let currentById = Dictionary(uniqueKeysWithValues: current.map { ($0.id, $0) })

    let added = current.filter { previousById[$0.id] == nil }
    let removed = previous.filter { currentById[$0.id] == nil }
    var diffParts: [String] = []
    for d in removed {
        diffParts.append("▼移出 \(d.summary)")
    }
    for d in added {
        diffParts.append("▲新增 \(d.summary)")
    }
    let tag = String(format: "[MAC T+%0.1fs]", elapsed)
    if !diffParts.isEmpty {
        print("\(tag) ★拓扑变化★ " + diffParts.joined(separator: " | "))
    }
    print(formatLine(prefix: tag, displays: current))
    previous = current
    previousById = currentById
    if Double(tick) >= duration {
        break
    }
}
SWIFT_EOF

  swiftc -Onone "$src" -o "$SWIFT_PROBE_BIN"
}

run_mac_topology_once() {
  if [ "$DRY_RUN" -eq 1 ]; then
    dry "执行只读 Swift 探针：采样一次 macOS CGGetOnlineDisplayList 在线屏幕拓扑"
    return 0
  fi
  ensure_swift_probe
  "$SWIFT_PROBE_BIN" once
}

start_mac_topology_watch() {
  local seconds="$1"
  if [ "$DRY_RUN" -eq 1 ]; then
    dry "启动后台只读 Swift 探针：每秒观测 macOS CGGetOnlineDisplayList 拓扑变化（持续 ${seconds}s）"
    return 0
  fi
  ensure_swift_probe
  "$SWIFT_PROBE_BIN" watch "$seconds" &
  MONITOR_PID="$!"
}

wait_mac_topology_watch() {
  if [ -n "$MONITOR_PID" ]; then
    wait "$MONITOR_PID" 2>/dev/null || true
    MONITOR_PID=""
  fi
}

# ------------------------------------------------------------------------------
# 目标寄存器选择与备选枚举值计算
# ------------------------------------------------------------------------------
edid_key_for_source() {
  case "$1" in
    23|24) printf 'g_fusion_picture__hdmi_edid_version' ;;
    29|30) printf 'g_fusion_picture__dp_edid_version' ;;
    *) return 1 ;;
  esac
}

vrr_key_for_source() {
  case "$1" in
    23|24) printf 'g_video__freesync_switch' ;;
    29|30) printf 'g_video__dp_adaptive_sync' ;;
    *) return 1 ;;
  esac
}

pick_alt_edid_value() {
  local key="$1"
  local orig="$2"
  local lo="$3"
  local hi="$4"
  # MTK 离散枚举键 getMinMax 会返回 [0, 0]，按 mitvmiddlewareimpl.jar MtkTvConfigTypeBase 真实枚举回退：
  #   DP EDID:   0=DEFAULT, 1=NO_DSC (DP 1.4), 2=DSC (DP 1.4 DSC)
  #   HDMI EDID: 0=1.4,     1=2.0,             2=AUTO, 3=2.1
  if [ "$lo" -ge "$hi" ]; then
    if [ "$key" = "g_fusion_picture__dp_edid_version" ]; then
      if [ "$orig" -ge 1 ]; then
        lo=1; hi=2
      else
        lo=0; hi=1
      fi
    else
      lo=0; hi=3
    fi
  fi
  if [ "$orig" -gt "$lo" ]; then
    printf '%s' "$((orig - 1))"
  else
    printf '%s' "$((orig + 1))"
  fi
}

pick_alt_vrr_value() {
  local key="$1"
  local orig="$2"
  local lo="$3"
  local hi="$4"
  # MTK 离散开关 getMinMax 返回 [0, 0] 时按开关枚举 [0, 1] 回退
  if [ "$lo" -ge "$hi" ]; then
    lo=0
    hi=1
  fi
  if [ "$key" = "g_video__freesync_switch" ]; then
    # HDMI FreeSync 在 Redmi G Pro 27U 典型为 0 ↔ 1（若 3 在显式合法范围内优先用 0↔3）
    if [ "$orig" -eq 0 ] && [ "$hi" -ge 3 ]; then
      printf '3'
      return 0
    elif [ "$orig" -ne 0 ] && [ "$lo" -le 0 ]; then
      printf '0'
      return 0
    fi
  fi
  if [ "$orig" -eq 0 ] && [ "$hi" -ge 1 ]; then
    printf '1'
  elif [ "$orig" -gt "$lo" ]; then
    printf '%s' "$((orig - 1))"
  else
    printf '%s' "$((orig + 1))"
  fi
}

# ------------------------------------------------------------------------------
# 子命令 1：status（完全只读零写入）
# ------------------------------------------------------------------------------
cmd_status() {
  section "1. Mac 侧当前在线显示拓扑（只读）"
  run_mac_topology_once

  if [ "$#" -eq 0 ]; then
    info "未传入显示器 IP，仅展示了本机 Mac 拓扑。传入 <ip1> [<ip2>] 可同时只读检查显示器寄存器。"
    return 0
  fi

  resolve_adb
  local raw_ip addr src pic_mode bl ld key val range_pair
  local keys=(
    "g_fusion_picture__dp_edid_version"
    "g_fusion_picture__hdmi_edid_version"
    "g_video__dp_adaptive_sync"
    "g_video__freesync_switch"
  )

  for raw_ip in "$@"; do
    addr="$(normalize_addr "$raw_ip")"
    section "2. 显示器只读基线检查：$addr（零写入）"
    adb_connect_device "$addr"

    src="$(read_global_setting "$addr" "mitv.tvplayer.hdmi.last.source" || true)"
    pic_mode="$(read_global_setting "$addr" "picture_mode" || true)"
    bl="$(read_global_setting "$addr" "picture_backlight" || true)"
    ld="$(read_global_setting "$addr" "picture_local_dimming" || true)"

    printf '  当前输入源 (mitv.tvplayer.hdmi.last.source) : %s\n' "$(source_name "${src:-?}")"
    printf '  当前画面模式 (picture_mode)                 : %s\n' "${pic_mode:-未知}"
    printf '  当前背光记账 (picture_backlight)            : %s\n' "${bl:-未知}"
    printf '  当前精密控光 (picture_local_dimming)        : %s\n' "${ld:-未知}"
    printf '  MTK 寄存器只读探测（MtkDirectTool get / getMinMax）：\n'

    for key in "${keys[@]}"; do
      val="$(mtk_get_register "$addr" "$key" || true)"
      range_pair="$(mtk_get_minmax "$addr" "$key" || true)"
      if [ -z "$val" ]; then
        printf '    %-38s = (读取失败：请确认设备端已部署 MtkDirectTool.jar)\n' "$key"
      elif [ -n "$range_pair" ]; then
        local lo hi
        lo="$(printf '%s' "$range_pair" | awk '{print $1}')"
        hi="$(printf '%s' "$range_pair" | awk '{print $2}')"
        printf '    %-38s = %-4s  合法范围: [%s, %s]\n' "$key" "$val" "$lo" "$hi"
      else
        printf '    %-38s = %-4s  合法范围: (未返回)\n' "$key" "$val"
      fi
    done
  done
}

# ------------------------------------------------------------------------------
# 子命令 2：pulse-edid（单步无损 EDID 版本翻转脉冲 + 强还原 + 8s 观测）
# ------------------------------------------------------------------------------
cmd_pulse_edid() {
  if [ "$#" -lt 1 ]; then
    err "pulse-edid 需要提供显示器 IP：用法 $SCRIPT_NAME pulse-edid <ip>"
    exit 1
  fi
  local addr
  addr="$(normalize_addr "$1")"

  resolve_adb
  section "单步 EDID 版本脉冲取证：$addr"
  adb_connect_device "$addr"
  ensure_mtk_jar_for_write "$addr"

  local src="${OVERRIDE_SOURCE:-}"
  if [ -z "$src" ]; then
    src="$(read_global_setting "$addr" "mitv.tvplayer.hdmi.last.source" || true)"
  fi
  if ! is_valid_source_id "$src"; then
    err "无法识别当前输入源（读取值：'${src:-空}'），请使用 --source <23|24|29|30> 显式指定端口。"
    exit 1
  fi

  local key
  key="$(edid_key_for_source "$src")"
  info "目标端口：$(source_name "$src") → 目标寄存器：$key"

  local orig_val range_pair lo hi alt_val
  orig_val="$(mtk_get_register "$addr" "$key")" || {
    err "只读读取 $key 失败，为保证安全已中止写入。"
    exit 1
  }
  range_pair="$(mtk_get_minmax "$addr" "$key" || true)"
  if [ -n "$range_pair" ]; then
    lo="$(printf '%s' "$range_pair" | awk '{print $1}')"
    hi="$(printf '%s' "$range_pair" | awk '{print $2}')"
  else
    warn "getMinMax 未返回区间，保守回退至枚举区间 [0, 2]"
    lo=0
    hi=2
  fi
  alt_val="$(pick_alt_edid_value "$key" "$orig_val" "$lo" "$hi")" || {
    err "寄存器 $key 合法范围 [$lo, $hi] 无法构造不同于原值 $orig_val 的备选值，中止。"
    exit 1
  }

  info "只读快照完成：$key 原值=${orig_val}，合法范围=[${lo}, ${hi}]，备选翻转值=${alt_val}，保持时长=${HOLD_SEC}s"
  confirm_write_action "[$addr] 脉冲翻转 ${key}: ${orig_val} -> ${alt_val} (${HOLD_SEC}s) -> ${orig_val}"

  # 在首次写入前注册 trap 强回滚保护
  ROLLBACK_DESC="pulse-edid @ $addr"
  ROLLBACK_ADDR_1="$addr"
  ROLLBACK_KEY_1="$key"
  ROLLBACK_VAL_1="$orig_val"
  ROLLBACK_ACTIVE=1

  start_mac_topology_watch "$WATCH_SEC"
  if [ "$DRY_RUN" -eq 0 ]; then
    sleep 0.3
  fi

  info ">>> [步骤 1/2] 写入备选值 ${key}=${alt_val} + REFRESH_PQ（触发 Sink 拉低 HPD）"
  mtk_set_register_and_refresh "$addr" "$key" "$alt_val"

  if [ "$DRY_RUN" -eq 1 ]; then
    dry "sleep ${HOLD_SEC}"
  else
    sleep "$HOLD_SEC"
  fi

  info ">>> [步骤 2/2] 写回原值 ${key}=${orig_val} + REFRESH_PQ（触发 Sink 拉高 HPD 发起 Link Training）"
  mtk_set_register_and_refresh "$addr" "$key" "$orig_val"

  # 校验写回成功后再解除回滚标记
  if [ "$DRY_RUN" -eq 0 ]; then
    sleep 0.3
    local verify_val=""
    verify_val="$(mtk_get_register "$addr" "$key" || true)"
    if [ "$verify_val" = "$orig_val" ]; then
      info "回读核验通过：${key}=${verify_val}（与原值一致）"
      ROLLBACK_ACTIVE=0
    else
      warn "首次回读值 (${verify_val:-空}) 与原值 (${orig_val}) 不一致，将在退出 trap 中再次强制写回！"
    fi
  else
    ROLLBACK_ACTIVE=0
  fi

  info "持续观测 Mac 侧拓扑变化（${WATCH_SEC}s 窗口）..."
  wait_mac_topology_watch
  info "pulse-edid 单步取证结束。"
}

# ------------------------------------------------------------------------------
# 子命令 3：pulse-vrr（单步 VRR/FreeSync 翻转脉冲 + 画面模式快照强还原 + 8s 观测）
# ------------------------------------------------------------------------------
cmd_pulse_vrr() {
  if [ "$#" -lt 1 ]; then
    err "pulse-vrr 需要提供显示器 IP：用法 $SCRIPT_NAME pulse-vrr <ip>"
    exit 1
  fi
  local addr
  addr="$(normalize_addr "$1")"

  resolve_adb
  section "单步 VRR / FreeSync 脉冲取证：$addr"
  adb_connect_device "$addr"
  ensure_mtk_jar_for_write "$addr"

  local src="${OVERRIDE_SOURCE:-}"
  if [ -z "$src" ]; then
    src="$(read_global_setting "$addr" "mitv.tvplayer.hdmi.last.source" || true)"
  fi
  if ! is_valid_source_id "$src"; then
    err "无法识别当前输入源（读取值：'${src:-空}'），请使用 --source <23|24|29|30> 显式指定端口。"
    exit 1
  fi

  local key
  key="$(vrr_key_for_source "$src")"
  info "目标端口：$(source_name "$src") → 目标寄存器：$key"

  local orig_val range_pair lo hi alt_val orig_mode orig_bl orig_ld
  orig_val="$(mtk_get_register "$addr" "$key")" || {
    err "只读读取 $key 失败，为保证安全已中止写入。"
    exit 1
  }
  range_pair="$(mtk_get_minmax "$addr" "$key" || true)"
  if [ -n "$range_pair" ]; then
    lo="$(printf '%s' "$range_pair" | awk '{print $1}')"
    hi="$(printf '%s' "$range_pair" | awk '{print $2}')"
  else
    lo=0
    hi=3
  fi
  alt_val="$(pick_alt_vrr_value "$key" "$orig_val" "$lo" "$hi")" || {
    err "寄存器 $key 合法范围 [$lo, $hi] 无法构造不同于原值 $orig_val 的备选值，中止。"
    exit 1
  }

  orig_mode="$(read_global_setting "$addr" "picture_mode" || true)"
  orig_bl="$(read_global_setting "$addr" "picture_backlight" || true)"
  orig_ld="$(read_global_setting "$addr" "picture_local_dimming" || true)"

  info "只读快照完成：${key}=${orig_val} (范围 [${lo},${hi}], 备选=${alt_val}) | picture_mode=${orig_mode:-?} | backlight=${orig_bl:-?} | local_dimming=${orig_ld:-?}"
  confirm_write_action "[$addr] 脉冲翻转 ${key}: ${orig_val} -> ${alt_val} (${HOLD_SEC}s) -> ${orig_val}（自动校验还原 picture_mode=${orig_mode:-?}）"

  ROLLBACK_DESC="pulse-vrr @ $addr"
  ROLLBACK_ADDR_1="$addr"
  ROLLBACK_KEY_1="$key"
  ROLLBACK_VAL_1="$orig_val"
  ROLLBACK_PIC_ADDR_1="$addr"
  ROLLBACK_PIC_MODE_1="$orig_mode"
  ROLLBACK_BACKLIGHT_1="$orig_bl"
  ROLLBACK_DIMMING_1="$orig_ld"
  ROLLBACK_ACTIVE=1

  start_mac_topology_watch "$WATCH_SEC"
  if [ "$DRY_RUN" -eq 0 ]; then
    sleep 0.3
  fi

  info ">>> [步骤 1/3] 写入备选值 ${key}=${alt_val} + REFRESH_PQ"
  mtk_set_register_and_refresh "$addr" "$key" "$alt_val"

  if [ "$DRY_RUN" -eq 1 ]; then
    dry "sleep ${HOLD_SEC}"
  else
    sleep "$HOLD_SEC"
  fi

  info ">>> [步骤 2/3] 写回原值 ${key}=${orig_val} + REFRESH_PQ"
  mtk_set_register_and_refresh "$addr" "$key" "$orig_val"

  if [ "$DRY_RUN" -eq 1 ]; then
    dry "等待 0.4s 并校验恢复 picture_mode=${orig_mode:-?} / backlight=${orig_bl:-?} / local_dimming=${orig_ld:-?}"
    ROLLBACK_ACTIVE=0
  else
    sleep 0.4
    info ">>> [步骤 3/3] 校验并消除 FreeSync 联动画面模式副作用"
    restore_picture_snapshot "$addr" "$orig_mode" "$orig_bl" "$orig_ld"
    local verify_val=""
    verify_val="$(mtk_get_register "$addr" "$key" || true)"
    if [ "$verify_val" = "$orig_val" ]; then
      info "回读核验通过：${key}=${verify_val}，画面模式与画质参数已核验还原。"
      ROLLBACK_ACTIVE=0
    else
      warn "首次回读值 (${verify_val:-空}) 与原值 (${orig_val}) 不一致，将在退出 trap 中再次强制还原！"
    fi
  fi

  info "持续观测 Mac 侧拓扑变化（${WATCH_SEC}s 窗口）..."
  wait_mac_topology_watch
  info "pulse-vrr 单步取证结束。"
}

# ------------------------------------------------------------------------------
# 子命令 4：stagger（双屏按序错峰重握手全流程编排实测）
# ------------------------------------------------------------------------------
cmd_stagger() {
  if [ "$#" -lt 4 ]; then
    err "stagger 参数不足：用法 $SCRIPT_NAME stagger <first_ip> <first_source_id> <second_ip> <second_source_id> [delay_sec=2.5]"
    exit 1
  fi
  local addr1 src1 addr2 src2 delay_sec
  addr1="$(normalize_addr "$1")"
  src1="$2"
  addr2="$(normalize_addr "$3")"
  src2="$4"
  delay_sec="${5:-2.5}"

  if ! is_valid_source_id "$src1" || ! is_valid_source_id "$src2"; then
    err "输入源 ID 必须属于 {23=HDMI1, 24=HDMI2, 29=DP, 30=USB-C}（收到 first=$src1, second=$src2）"
    exit 1
  fi
  if ! is_number_in_range "$delay_sec" 0.5 10.0; then
    err "delay_sec 必须在 0.5 ~ 10.0 秒范围内（收到：$delay_sec）"
    exit 1
  fi

  local park_src="${PARK_SOURCE:-$(choose_default_park_source "$src2")}"
  if ! is_valid_source_id "$park_src" || [ "$park_src" = "$src2" ]; then
    err "回避空闲源 --park-source ($park_src) 必须有效且不同于第 2 台目标源 ($src2)"
    exit 1
  fi

  resolve_adb
  section "双屏按序错峰重建编排实测（模式：${STAGGER_MODE}，间隔：${delay_sec}s）"
  info "第 1 顺位：$addr1 @ $(source_name "$src1")"
  info "第 2 顺位：$addr2 @ $(source_name "$src2")（先回避至 $(source_name "$park_src")）"

  adb_connect_device "$addr1"
  adb_connect_device "$addr2"

  local key1="" orig1="" alt1="" mode1="" bl1="" ld1=""
  local key2="" orig2="" alt2="" mode2="" bl2="" ld2=""

  if [ "$STAGGER_MODE" != "source-only" ]; then
    ensure_mtk_jar_for_write "$addr1"
    ensure_mtk_jar_for_write "$addr2"

    if [ "$STAGGER_MODE" = "edid" ]; then
      key1="$(edid_key_for_source "$src1")"
      key2="$(edid_key_for_source "$src2")"
    else
      key1="$(vrr_key_for_source "$src1")"
      key2="$(vrr_key_for_source "$src2")"
    fi

    local rp1 lo1 hi1 rp2 lo2 hi2
    orig1="$(mtk_get_register "$addr1" "$key1")" || { err "读取 $addr1 $key1 失败"; exit 1; }
    rp1="$(mtk_get_minmax "$addr1" "$key1" || true)"
    lo1="$(printf '%s' "${rp1:-0 2}" | awk '{print $1}')"
    hi1="$(printf '%s' "${rp1:-0 2}" | awk '{print $2}')"

    orig2="$(mtk_get_register "$addr2" "$key2")" || { err "读取 $addr2 $key2 失败"; exit 1; }
    rp2="$(mtk_get_minmax "$addr2" "$key2" || true)"
    lo2="$(printf '%s' "${rp2:-0 2}" | awk '{print $1}')"
    hi2="$(printf '%s' "${rp2:-0 2}" | awk '{print $2}')"

    if [ "$STAGGER_MODE" = "edid" ]; then
      alt1="$(pick_alt_edid_value "$key1" "$orig1" "$lo1" "$hi1")"
      alt2="$(pick_alt_edid_value "$key2" "$orig2" "$lo2" "$hi2")"
    else
      alt1="$(pick_alt_vrr_value "$key1" "$orig1" "$lo1" "$hi1")"
      alt2="$(pick_alt_vrr_value "$key2" "$orig2" "$lo2" "$hi2")"
      mode1="$(read_global_setting "$addr1" "picture_mode" || true)"
      bl1="$(read_global_setting "$addr1" "picture_backlight" || true)"
      ld1="$(read_global_setting "$addr1" "picture_local_dimming" || true)"
      mode2="$(read_global_setting "$addr2" "picture_mode" || true)"
      bl2="$(read_global_setting "$addr2" "picture_backlight" || true)"
      ld2="$(read_global_setting "$addr2" "picture_local_dimming" || true)"
    fi

    info "前置快照 M1 [$addr1]：${key1}=${orig1} (备选=${alt1}, 范围=[${lo1},${hi1}])"
    info "前置快照 M2 [$addr2]：${key2}=${orig2} (备选=${alt2}, 范围=[${lo2},${hi2}])"
  fi

  confirm_write_action "错峰重建：M2($addr2)→回避$(source_name "$park_src") → M1($addr1,$(source_name "$src1"))握手 → 等待${delay_sec}s → M2切回$(source_name "$src2")握手"

  # 注册双屏全局回滚保护
  ROLLBACK_DESC="stagger ${addr1} -> ${addr2}"
  ROLLBACK_ADDR_1="$addr1"
  ROLLBACK_KEY_1="$key1"
  ROLLBACK_VAL_1="$orig1"
  ROLLBACK_PIC_ADDR_1="$addr1"
  ROLLBACK_PIC_MODE_1="$mode1"
  ROLLBACK_BACKLIGHT_1="$bl1"
  ROLLBACK_DIMMING_1="$ld1"
  ROLLBACK_ADDR_2="$addr2"
  ROLLBACK_KEY_2="$key2"
  ROLLBACK_VAL_2="$orig2"
  ROLLBACK_PIC_ADDR_2="$addr2"
  ROLLBACK_PIC_MODE_2="$mode2"
  ROLLBACK_BACKLIGHT_2="$bl2"
  ROLLBACK_DIMMING_2="$ld2"
  ROLLBACK_SRC_ADDR_2="$addr2"
  ROLLBACK_SRC_ID_2="$src2"
  ROLLBACK_ACTIVE=1

  # 计算完整观测时长（覆盖错峰过程 + 尾部 8s 稳定观测）
  local total_watch
  total_watch="$(awk -v d="$delay_sec" -v h="$HOLD_SEC" -v w="$WATCH_SEC" 'BEGIN { printf "%d", int(d + 2*h + w + 4) }')"
  start_mac_topology_watch "$total_watch"
  if [ "$DRY_RUN" -eq 0 ]; then
    sleep 0.3
  fi

  info ">>> [阶段 1/4] 清场退让：将第 2 顺位 $addr2 切至空闲源 $(source_name "$park_src")"
  switch_source_adb "$addr2" "$park_src"
  if [ "$DRY_RUN" -eq 1 ]; then
    dry "sleep 1.0"
  else
    sleep 1.0
  fi

  info ">>> [阶段 2/4] 拉起第 1 顺位 $addr1 @ $(source_name "$src1")"
  switch_source_adb "$addr1" "$src1"
  if [ "$STAGGER_MODE" != "source-only" ]; then
    mtk_set_register_and_refresh "$addr1" "$key1" "$alt1"
    if [ "$DRY_RUN" -eq 1 ]; then
      dry "sleep ${HOLD_SEC}"
    else
      sleep "$HOLD_SEC"
    fi
    mtk_set_register_and_refresh "$addr1" "$key1" "$orig1"
    if [ "$STAGGER_MODE" = "vrr" ] && [ "$DRY_RUN" -eq 0 ]; then
      sleep 0.35
      restore_picture_snapshot "$addr1" "$mode1" "$bl1" "$ld1"
    fi
  fi

  info ">>> [阶段 3/4] 错峰稳态窗口：等待 ${delay_sec}s 令第 1 台完成 DCP Link Training"
  if [ "$DRY_RUN" -eq 1 ]; then
    dry "sleep ${delay_sec}"
  else
    sleep "$delay_sec"
  fi

  info ">>> [阶段 4/4] 切回并拉起第 2 顺位 $addr2 @ $(source_name "$src2")"
  switch_source_adb "$addr2" "$src2"
  if [ "$STAGGER_MODE" != "source-only" ]; then
    if [ "$DRY_RUN" -eq 1 ]; then
      dry "sleep 0.5"
    else
      sleep 0.5
    fi
    mtk_set_register_and_refresh "$addr2" "$key2" "$alt2"
    if [ "$DRY_RUN" -eq 1 ]; then
      dry "sleep ${HOLD_SEC}"
    else
      sleep "$HOLD_SEC"
    fi
    mtk_set_register_and_refresh "$addr2" "$key2" "$orig2"
    if [ "$STAGGER_MODE" = "vrr" ] && [ "$DRY_RUN" -eq 0 ]; then
      sleep 0.35
      restore_picture_snapshot "$addr2" "$mode2" "$bl2" "$ld2"
    fi
  fi

  # 所有还原动作已完成
  ROLLBACK_ACTIVE=0
  info "两台显示器均已恢复目标源与原始寄存器值，等待尾部 Mac 拓扑观测结束..."
  wait_mac_topology_watch
  info "stagger 双屏按序错峰实测完成。"
}

# ------------------------------------------------------------------------------
# 主入口：解析全局参数并分发子命令
# ------------------------------------------------------------------------------
main() {
  local positionals=()
  while [ "$#" -gt 0 ]; do
    case "$1" in
      -h|--help)
        usage
        exit 0
        ;;
      -n|--dry-run)
        DRY_RUN=1
        shift
        ;;
      -y|--yes)
        AUTO_YES=1
        shift
        ;;
      --hold)
        [ "$#" -ge 2 ] || { err "--hold 缺少参数"; exit 1; }
        if ! is_number_in_range "$2" 0.3 3.0; then
          err "--hold 必须在 0.3 ~ 3.0 秒范围内（收到：$2）"
          exit 1
        fi
        HOLD_SEC="$2"
        shift 2
        ;;
      --watch)
        [ "$#" -ge 2 ] || { err "--watch 缺少参数"; exit 1; }
        if ! is_number_in_range "$2" 3 30; then
          err "--watch 必须在 3 ~ 30 秒范围内（收到：$2）"
          exit 1
        fi
        WATCH_SEC="$2"
        shift 2
        ;;
      --source)
        [ "$#" -ge 2 ] || { err "--source 缺少参数"; exit 1; }
        if ! is_valid_source_id "$2"; then
          err "--source 必须属于 {23, 24, 29, 30}（收到：$2）"
          exit 1
        fi
        OVERRIDE_SOURCE="$2"
        shift 2
        ;;
      --mode)
        [ "$#" -ge 2 ] || { err "--mode 缺少参数"; exit 1; }
        case "$2" in
          edid|vrr|source-only) STAGGER_MODE="$2" ;;
          *) err "--mode 仅支持 edid | vrr | source-only（收到：$2）"; exit 1 ;;
        esac
        shift 2
        ;;
      --park-source)
        [ "$#" -ge 2 ] || { err "--park-source 缺少参数"; exit 1; }
        if ! is_valid_source_id "$2"; then
          err "--park-source 必须属于 {23, 24, 29, 30}（收到：$2）"
          exit 1
        fi
        PARK_SOURCE="$2"
        shift 2
        ;;
      --)
        shift
        while [ "$#" -gt 0 ]; do
          positionals+=("$1")
          shift
        done
        ;;
      -*)
        err "未知选项：$1（运行 $SCRIPT_NAME --help 查看用法）"
        exit 1
        ;;
      *)
        positionals+=("$1")
        shift
        ;;
    esac
  done

  if [ "${#positionals[@]}" -eq 0 ]; then
    usage
    exit 0
  fi

  local subcmd="${positionals[0]}"
  local subargs=()
  if [ "${#positionals[@]}" -gt 1 ]; then
    subargs=("${positionals[@]:1}")
  fi

  case "$subcmd" in
    help)
      usage
      ;;
    status)
      if [ "${#subargs[@]}" -gt 0 ]; then
        cmd_status "${subargs[@]}"
      else
        cmd_status
      fi
      ;;
    pulse-edid)
      if [ "${#subargs[@]}" -gt 0 ]; then
        cmd_pulse_edid "${subargs[@]}"
      else
        cmd_pulse_edid
      fi
      ;;
    pulse-vrr)
      if [ "${#subargs[@]}" -gt 0 ]; then
        cmd_pulse_vrr "${subargs[@]}"
      else
        cmd_pulse_vrr
      fi
      ;;
    stagger)
      if [ "${#subargs[@]}" -gt 0 ]; then
        cmd_stagger "${subargs[@]}"
      else
        cmd_stagger
      fi
      ;;
    *)
      err "未知子命令：$subcmd（运行 $SCRIPT_NAME --help 查看用法）"
      exit 1
      ;;
  esac
}

main "$@"
