# MonitorSwitch

[简体中文](README.md) | **English**

Control the **Redmi G Pro 27U monitor** straight from your computer: switch inputs, adjust backlight and volume, without reaching for the buttons on the back or the remote.

| macOS | Windows tray |
| :---: | :---: |
| <img src="screenshot-macos.png" alt="MonitorSwitch macOS control panel" width="360"> | <img src="screenshot-windows.png" alt="MonitorSwitch Windows tray panel" width="360"> |

> The app interface is currently in Simplified Chinese. Chinese labels are shown in parentheses below where they help.

## Features

- 🔀 **Switch inputs**: DP / HDMI 1 / HDMI 2 / USB-C in one click
- 🔆 **Backlight** and 🔊 **volume / mute**: drag a slider, applied instantly
- ⌨️ **Keyboard control**: use your keyboard's volume keys (and brightness keys on macOS) for the monitor
- 🔵 **Bluetooth mode** (macOS): the monitor needs no network, and responds faster
- 🖥 **Multiple monitors** (macOS): set up each one and switch between them
- ⏻ **Display on/off** (macOS): turn any screen off or on individually, including the MacBook's built-in display

## Compatibility

| | macOS | Windows |
|---|:---:|:---:|
| System | macOS 13 or later | Windows 10 1809 or later, x64 |
| Wireless ADB | ✅ | ✅ |
| Bluetooth | ✅ | — |
| Multiple monitors, display on/off | ✅ | — |

| Monitor | Status |
|---|---|
| Redmi G Pro 27U (2025) | ✅ Tested |
| Redmi G Pro 27U (2026) | 🔶 Expected to work, feedback welcome |

## Choose a connection

| | Bluetooth (recommended) | Wireless ADB |
|---|---|---|
| Platform | macOS | macOS, Windows |
| On the monitor | Install a small companion app | Nothing to install |
| Monitor network | Not needed | Same local network as the computer |
| On the computer | No extra dependency | `adb` required |
| Responsiveness | Faster | Fast |

On macOS you can enable both. The app uses whichever is faster and keeps the other as a backup.

## Quick start

All downloads are on the [Releases page](https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases).

### macOS · Bluetooth mode (recommended)

Only step 1 needs your hands. The rest can be [handed to an AI assistant](#hand-it-to-an-ai-assistant).

1. On the monitor, open **Settings → Account & Security → ADB debugging** (设置 → 账号与安全 → ADB 调试), and make sure the monitor and the Mac are on the same local network.
2. Install adb on the Mac: `brew install android-platform-tools`
3. Download `MonitorSwitch-*-macOS.zip`, unzip it, drag `MonitorSwitch.app` into Applications and open it.
4. In the setup guide, enter the monitor's IP address and click "Enable Bluetooth via ADB" (通过 ADB 一键启用蓝牙).
5. When the monitor asks for authorization, choose "Always allow" (始终允许) with the remote.

The app installs the Bluetooth service on the monitor and pairs with it automatically. Once connected, you can turn off Wi-Fi on the monitor.

<details>
<summary>Prefer not to use ADB? Install from a USB drive</summary>

1. Download `MonitorSwitchBLE-*.apk`, copy it to a USB drive, plug it into the monitor, then open and install it from the file manager.
2. Open "MonitorSwitch BLE", allow the Bluetooth permission with the remote, and note the **Device ID** (设备 ID) and **pairing Token** (配对 Token) on screen.
3. In MonitorSwitch on the Mac, enable Bluetooth (蓝牙), click "Scan nearby" (扫描附近), pick that Device ID and enter the Token.

</details>

### macOS · Wireless ADB mode

1. Install adb on the Mac: `brew install android-platform-tools`
2. On the monitor, open **Settings → Account & Security → ADB debugging** (设置 → 账号与安全 → ADB 调试), and make sure the monitor and the Mac are on the same local network.
3. Download `MonitorSwitch-*-macOS.zip`, unzip it and drag `MonitorSwitch.app` into Applications.
4. Open the app, enable Wireless ADB (无线 ADB) in the setup guide and enter the monitor's IP address.
5. When the monitor asks for authorization, choose "Always allow" (始终允许) with the remote.

### Windows

1. Install adb ([Android platform-tools](https://developer.android.com/tools/releases/platform-tools)) on the PC.
2. On the monitor, open **Settings → Account & Security → ADB debugging** (设置 → 账号与安全 → ADB 调试), and make sure the monitor and the PC are on the same local network.
3. Download and run `MonitorSwitch-*-Windows-x64-Setup.exe`.
4. On first launch, enter the monitor's IP address.
5. When the monitor asks for authorization, choose "Always allow" (始终允许) with the remote.

## Hand it to an AI assistant

If you use an AI coding assistant such as Claude Code or Codex, it can do the installation and setup. Turn on ADB debugging on the monitor first, then send it this:

```text
Follow https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/blob/main/docs/AGENT-SETUP.md
to install and set up MonitorSwitch for me. My monitor's IP is <MONITOR IP>.
```

You only need to click a few permission prompts on the monitor and the Mac.

## Everyday use

| To do this | Do this |
|---|---|
| Open the control panel | Click the menu bar icon (macOS) or tray icon (Windows) |
| Switch input | Click the input you want in the panel |
| Adjust backlight or volume | Drag the sliders in the panel |
| Use the keyboard | Enable volume key capture (接管键盘音量键) in Settings; on macOS you can also enable brightness key capture (接管键盘亮度键) |
| Adjust the computer's own volume or brightness instead | Hold Option (macOS) or Alt (Windows) while pressing the key |
| Change which monitor you control (macOS) | Click the monitor name at the top of the panel |
| Turn a screen off or on (macOS) | Use the display switches in the panel |
| Add a monitor or change its connection | Open Settings (设置…) |

On macOS, the keys adjust **the monitor your pointer is on**. When the pointer is on the MacBook's built-in display, the keys control the Mac as usual.

## Troubleshooting

**macOS says the developer cannot be verified on first launch**
The app is not notarized by Apple. Go to System Settings → Privacy & Security and click "Open Anyway" at the bottom of the page.

**Keyboard keys do nothing (macOS)**
Allow MonitorSwitch in System Settings → Privacy & Security → Accessibility.

**The monitor does not show up in the Bluetooth scan**
Make sure "MonitorSwitch BLE" has been opened once on the monitor, has the Bluetooth permission, and reports the Bluetooth service as running.

**Token verification failed**
Check that the Token entered on the Mac matches the one shown on the monitor.

**Wireless ADB will not connect (macOS)**
Allow MonitorSwitch in System Settings → Privacy & Security → Local Network, then click "Restart ADB" (重启 ADB) in the app.

**Bluetooth drops after the monitor sleeps**
In "MonitorSwitch BLE" on the monitor, enable the accessibility keep-alive and turn off battery optimization.

**Bring back screens that were turned off (macOS)**
Click "Enable all" (全部开启) in the panel. Quitting the app also restores them.

## Development

```bash
./test.sh                  # run the macOS unit tests
./build.sh                 # build the macOS app
./android/build-apk.sh     # build the monitor-side APK
```

Windows builds, project layout, the Bluetooth protocol and implementation notes are in the [technical documentation](docs/TECHNICAL.md) and the [Windows notes](windows/README.md) (both in Chinese).

## Acknowledgements

The underlying monitor control method comes from the open-source project [YiHoooong/Mimonitor_Toolbox](https://github.com/YiHoooong/Mimonitor_Toolbox) (MIT). This project bundles its `MtkDirectTool.jar`.

## License

[MIT](LICENSE)
