# Agent setup runbook

Instructions for an AI coding agent (or a script) setting up MiDisplay on a user's Mac. The goal: the user ends up controlling their Redmi G Pro 27U over Bluetooth, having only clicked a few permission prompts.

## What only the user can do

Ask for these up front. You cannot do them.

1. On the monitor: **Settings → Account & Security → ADB debugging** (设置 → 账号与安全 → ADB 调试) must be set to Allow, and the monitor must be on the same LAN as the Mac. *(If ADB debugging is not listed yet, first go to **Settings → About** / 设置 → 关于 and press OK 5–7 times on **Product Model** / 产品型号 to unlock Developer Mode.)*
2. On the monitor: choose **Always allow** (始终允许) when the ADB authorization dialog appears on first connect.
3. On the Mac: allow the Bluetooth and Local Network prompts for MiDisplay, and confirm the "enable Bluetooth" dialog you trigger in step 3.

You also need the monitor's IP address. Ask the user (it is shown in the monitor's network settings) unless `adb devices` already lists it.

## Steps

### 1. Install the app (adb is pre-bundled)

Download `MiDisplay-*-macOS.zip` from the project's Releases page, verify it against the published `SHA256SUMS` file, unzip, and move `MiDisplay.app` to `/Applications`. Then launch it once:

```bash
open -a MiDisplay
```

The release build bundles `adb` at `/Applications/MiDisplay.app/Contents/Resources/adb` (you can use `ADB="${ADB:-$(command -v adb || echo /Applications/MiDisplay.app/Contents/Resources/adb)}"` in steps 2 and 4 without installing Homebrew packages).

The release build is not notarized. If macOS blocks the first launch (or reports the app as damaged), tell the user to allow it in System Settings → Privacy & Security, or clear the quarantine attribute with `xattr -cr /Applications/MiDisplay.app`.

### 2. Check that ADB reaches the monitor

```bash
adb connect <MONITOR_IP>:5555
adb -s <MONITOR_IP>:5555 get-state     # expect: device
```

| Output | Meaning | Action |
|---|---|---|
| `device` | Ready | Continue |
| `unauthorized` | Dialog not accepted on the monitor | Ask the user to choose "Always allow", then retry |
| `Connection refused` | ADB debugging is off, or wrong IP | Ask the user to check step 1 |
| `No route to host` | macOS Local Network permission is missing for the program running adb | Ask the user to allow it in System Settings → Privacy & Security → Local Network |

### 3. Trigger one-click Bluetooth setup

```bash
open "midisplay://provision?adb=<MONITOR_IP>&name=<URL-ENCODED NAME>"
```

(`monitorswitch://provision?...` is also accepted for backward compatibility.)

`name` is optional. The app shows a confirmation dialog; the user must click **启用蓝牙** (Enable Bluetooth). The app then, over ADB:

- installs the bundled monitor-side APK (`com.monitorswitch.ble`),
- grants its Bluetooth permissions and enables keep-alive,
- generates a random pairing token and pushes it to the monitor,
- reads back the monitor's device ID and saves the monitor in its own configuration.

It takes a few seconds and ends with a result dialog. No token or device ID passes through you, and you should not ask the user for one.

Repeat this step for each additional monitor.

### 4. Verify

Ask the user whether the MiDisplay panel shows the monitor as connected over Bluetooth (蓝牙). On the monitor side you can check that the service is running:

```bash
adb -s <MONITOR_IP>:5555 shell dumpsys activity services com.monitorswitch.ble | grep BleControlService
```

Once Bluetooth works, ADB is only a standby channel. The user may leave it on, or turn off ADB debugging and Wi-Fi on the monitor.

## If something fails

| Result dialog says | Action |
|---|---|
| APK not bundled (未内置显示器端 APK) | The app was built from source without the APK. Use a release build, or run `./android/build-apk.sh` then `./build.sh`. |
| adb not found (未找到 adb) | Redo step 1, then retry step 3. |
| Different signature (不同签名) | An APK signed with another key is installed. With the user's consent run `adb -s <MONITOR_IP>:5555 uninstall com.monitorswitch.ble`, then retry step 3. This resets that monitor's token and device ID. |
| Service did not start (蓝牙服务未能启动) | Ask the user to open "MiDisplay BLE" once on the monitor, then retry step 3. |

## Do not

- Do not edit MiDisplay's preferences (`defaults write com.midisplay.app …`) to add monitors. Use the URL in step 3.
- Do not uninstall the monitor-side APK, change its token, or switch the monitor's input without the user asking.
- Do not send the monitor's token, device ID or IP address to any external service.

## Without the Mac app

`android/install-apk.sh <MONITOR_IP> [TOKEN]` (from a source checkout, after `android/build-apk.sh`) performs the monitor-side half only. Its last output line is JSON: `{"deviceId":"…","token":"…","adb":"…"}`.
