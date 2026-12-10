#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"

if [[ $# -lt 1 || $# -gt 2 || ! $1 =~ ^[0-9]{1,3}(\.[0-9]{1,3}){3}(:[0-9]{1,5})?$ ]]; then
    echo "用法：$0 <ip[:5555]> [token]" >&2
    exit 2
fi

export LC_ALL=C
serial="$1"
[[ "$serial" == *:* ]] || serial="$serial:5555"
if [[ $# -eq 2 ]]; then
    token="$2"
else
    # 未指定 Token 时生成 8 位随机数字，避免所有显示器共用同一个公开默认值。
    token="$(od -An -N8 -tu1 /dev/urandom | awk '{ for (i = 1; i <= NF; i++) printf "%d", $i % 10 }')"
fi
if [[ ${#token} -lt 1 || ${#token} -gt 113 || "$token" =~ [[:cntrl:]] ]]; then
    echo "Token 需为 1–113 字节且不含控制字符。" >&2
    exit 2
fi
token_hex="$(printf '%s' "$token" | od -An -v -tx1 | tr -d '[:space:]')"

apk="$PWD/build/MiDisplayBLE.apk"
if [[ ! -f "$apk" && -f "$PWD/build/MonitorSwitchBLE.apk" ]]; then
    apk="$PWD/build/MonitorSwitchBLE.apk"
fi
if [[ ! -f "$apk" ]]; then
    echo "请先运行 android/build-apk.sh。" >&2
    exit 1
fi
adb_path="$(command -v adb || true)"
if [[ -z "$adb_path" ]]; then
    adb_path="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-$HOME/Library/Android/sdk}}/platform-tools/adb"
fi
if [[ ! -x "$adb_path" ]]; then
    echo "找不到 Android platform-tools 中的 adb。" >&2
    exit 1
fi

package="com.monitorswitch.ble"
accessibility="$package/.KeepAliveAccessibilityService"
device=("$adb_path" -s "$serial")

"$adb_path" connect "$serial"
"${device[@]}" install -r -d "$apk"
for permission in BLUETOOTH_ADVERTISE BLUETOOTH_CONNECT BLUETOOTH_SCAN POST_NOTIFICATIONS WRITE_SECURE_SETTINGS; do
    "${device[@]}" shell pm grant "$package" "android.permission.$permission"
done
"${device[@]}" shell cmd deviceidle whitelist "+$package"

enabled="$( "${device[@]}" shell settings get secure enabled_accessibility_services | tr -d '\r' )"
[[ "$enabled" != "null" ]] || enabled=""
case ":$enabled:" in
    *":$accessibility:"*|*":$package/$package.KeepAliveAccessibilityService:"*) ;;
    *)
        updated="${enabled:+$enabled:}$accessibility"
        # adb passes the command through the device shell. Quote the whole existing list.
        quoted="${updated//\'/\'\\\'\'}"
        "${device[@]}" shell "settings put secure enabled_accessibility_services '$quoted'"
        ;;
esac
"${device[@]}" shell settings put secure accessibility_enabled 1

result="$( "${device[@]}" shell "am broadcast --include-stopped-packages \
    -n '$package/.MainActivity\$TokenReceiver' -a $package.ACTION_SET_TOKEN --es token_hex $token_hex" )"
if [[ "$result" != *"result=-1"* ]]; then
    echo "无法设置 APK 的蓝牙 Token。" >&2
    exit 1
fi
device_id=""
if [[ "$result" =~ data=\"([0-9A-F]{8})\" ]]; then
    device_id="${BASH_REMATCH[1]}"
fi
"${device[@]}" shell am start -W -n "$package/.MainActivity"
for attempt in 1 2 3 4 5; do
    if "${device[@]}" shell pidof "$package" >/dev/null; then
        printf 'MiDisplay BLE 进程已启动。\n连接方式：蓝牙\n设备 ID：%s\nToken：%s\n' "${device_id:-未知}" "$token"
        # 供脚本或 AI 助手解析的机器可读结果（始终是最后一行）
        printf '{"deviceId":"%s","token":"%s","adb":"%s"}\n' "$device_id" "$token" "$serial"
        exit 0
    fi
    sleep 1
done
echo "MiDisplay BLE 进程未启动。" >&2
exit 1
