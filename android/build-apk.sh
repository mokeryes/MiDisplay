#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"

sdk="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-$HOME/Library/Android/sdk}}"
tools="$sdk/build-tools/34.0.0"
platform="$sdk/platforms/android-34/android.jar"
jdk="${JAVA_HOME:-}"
if [[ ! -x "$jdk/bin/javac" ]] || [[ $("$jdk/bin/javac" -version 2>&1) != "javac 21."* ]]; then
    jdk="$(/usr/libexec/java_home -v 21 2>/dev/null)" || {
        echo "需要本机 JDK 21。" >&2
        exit 1
    }
fi
if [[ $("$jdk/bin/javac" -version 2>&1) != "javac 21."* ]]; then
    echo "需要本机 JDK 21。" >&2
    exit 1
fi
export JAVA_HOME="$jdk"
export PATH="$JAVA_HOME/bin:$PATH"

if [[ ! -f "$platform" ]]; then
    echo "找不到 Android SDK platforms;android-34（$platform）。" >&2
    exit 1
fi
for tool in aapt2 d8 zipalign apksigner; do
    if [[ ! -x "$tools/$tool" ]]; then
        echo "找不到 Android SDK build-tools;34.0.0 中的 $tool。" >&2
        exit 1
    fi
done
# Build Tools 34's D8 can fail on class files emitted by JDK 21.
d8="$sdk/cmdline-tools/latest/bin/d8"
[[ -x "$d8" ]] || d8="$tools/d8"

# 硬件直写工具随 APK 内置：运行时由 APK 释放并经 TvService 拷进 mitv.service 私有目录。
# 其中 VolDirectTool.jar 与 HpdDirectTool.jar 每次从 ../Assets/ 源码现场编译，确保 APK 与发布包同步最新实现。
assets_src="$PWD/../Assets"
if [[ ! -f "$assets_src/MtkDirectTool.jar" ]]; then
    echo "找不到内置资产 $assets_src/MtkDirectTool.jar。" >&2
    exit 1
fi
if [[ ! -f "$assets_src/VolDirectTool.java" ]]; then
    echo "找不到内置源码 $assets_src/VolDirectTool.java。" >&2
    exit 1
fi
if [[ ! -f "$assets_src/HpdDirectTool.java" ]]; then
    echo "找不到内置源码 $assets_src/HpdDirectTool.java。" >&2
    exit 1
fi

# 版本号以仓库根目录 VERSION.txt 为唯一来源；versionCode 单调递增，保证可覆盖升级。
version="$(tr -d '\r\n' < ../VERSION.txt)"
if [[ ! "$version" =~ ^([0-9]+)\.([0-9]+)\.([0-9]+)$ ]]; then
    echo "无效的版本号：$version" >&2
    exit 1
fi
if (( 10#${BASH_REMATCH[2]} > 99 || 10#${BASH_REMATCH[3]} > 99 )); then
    echo "次版本号与修订号需在 0–99 之间：$version" >&2
    exit 1
fi
version_code=$(( 10#${BASH_REMATCH[1]} * 10000 + 10#${BASH_REMATCH[2]} * 100 + 10#${BASH_REMATCH[3]} ))

umask 077
mkdir -p build .keystore
work="$(mktemp -d "$PWD/build/work.XXXXXXXX")"
trap 'rm -rf "$work"' EXIT
mkdir "$work/classes" "$work/dex" "$work/assets" "$work/vol-classes" "$work/vol-dex" "$work/hpd-classes" "$work/hpd-dex"
cp "$assets_src/MtkDirectTool.jar" "$work/assets/"

javac --release 17 -encoding UTF-8 -d "$work/vol-classes" "$assets_src/VolDirectTool.java"
jar cf "$work/vol-classes.jar" -C "$work/vol-classes" .
"$d8" --release --min-api 34 --lib "$platform" --output "$work/vol-dex" "$work/vol-classes.jar"
(
    cd "$work/vol-dex"
    zip -q "$work/assets/VolDirectTool.jar" classes.dex
)
chmod 644 "$work/assets/VolDirectTool.jar"
cp "$work/assets/VolDirectTool.jar" build/VolDirectTool.jar
chmod 644 build/VolDirectTool.jar

javac --release 8 -encoding UTF-8 -d "$work/hpd-classes" "$assets_src/HpdDirectTool.java"
jar cf "$work/hpd-classes.jar" -C "$work/hpd-classes" .
"$d8" --release --min-api 34 --lib "$platform" --output "$work/hpd-dex" "$work/hpd-classes.jar"
(
    cd "$work/hpd-dex"
    zip -q "$work/assets/HpdDirectTool.jar" classes.dex
)
chmod 644 "$work/assets/HpdDirectTool.jar"
cp "$work/assets/HpdDirectTool.jar" build/HpdDirectTool.jar
chmod 644 build/HpdDirectTool.jar

"$tools/aapt2" compile --dir res -o "$work/res.zip"
"$tools/aapt2" link -I "$platform" --manifest AndroidManifest.xml -A "$work/assets" \
    --version-code "$version_code" --version-name "$version" \
    -o "$work/unsigned.apk" "$work/res.zip"
javac --release 17 -encoding UTF-8 -classpath "$platform" -d "$work/classes" src/com/monitorswitch/ble/*.java
jar cf "$work/classes.jar" -C "$work/classes" .
"$d8" --release --min-api 34 --lib "$platform" --output "$work/dex" "$work/classes.jar"
(
    cd "$work/dex"
    zip -q "$work/unsigned.apk" classes.dex
)
"$tools/zipalign" -f 4 "$work/unsigned.apk" "$work/aligned.apk"

keystore="${ANDROID_KEYSTORE_PATH:-.keystore/monitorswitch.jks}"
ks_alias="${ANDROID_KEY_ALIAS:-monitorswitch}"
ks_pass="${ANDROID_KEYSTORE_PASS:-android}"
key_pass="${ANDROID_KEY_PASS:-$ks_pass}"
if [[ ! -f "$keystore" ]]; then
    if [[ -n "${ANDROID_KEYSTORE_PATH:-}" ]]; then
        echo "找不到指定的签名密钥：$keystore" >&2
        exit 1
    fi
    if [[ "${ANDROID_REQUIRE_KEYSTORE:-0}" == 1 ]]; then
        echo "发布构建必须提供固定签名密钥（ANDROID_KEYSTORE_PATH），否则每次签名不同、用户无法覆盖升级。" >&2
        exit 1
    fi
    keytool -genkeypair -storetype JKS -keystore "$work/monitorswitch.jks" \
        -storepass "$ks_pass" -keypass "$key_pass" -alias "$ks_alias" \
        -dname 'CN=MiDisplay BLE' -keyalg RSA -keysize 2048 -validity 10000
    # Keep the same signing key across rebuilds, including concurrent invocations.
    ln "$work/monitorswitch.jks" "$keystore" 2>/dev/null || [[ -f "$keystore" ]]
fi
"$tools/apksigner" sign --ks "$keystore" --ks-key-alias "$ks_alias" \
    --ks-pass "pass:$ks_pass" --key-pass "pass:$key_pass" --out "$work/MiDisplayBLE.apk" "$work/aligned.apk"
"$tools/apksigner" verify --verbose "$work/MiDisplayBLE.apk"
chmod 644 "$work/MiDisplayBLE.apk"
mv "$work/MiDisplayBLE.apk" build/MiDisplayBLE.apk
echo "构建完成：$PWD/build/MiDisplayBLE.apk"
