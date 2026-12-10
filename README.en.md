# MiDisplay

[简体中文](README.md) | **English**

Control your **Redmi G Pro 27U monitor** (2025 & 2026) right from your computer: switch inputs, adjust backlight with real-time step dimming and volume, and toggle picture modes and MiniLED local dimming without reaching behind the monitor or looking for the remote.

<p align="center">
  <img src="screenshot-macos.png" alt="MiDisplay control panel" width="400">
</p>

> The app UI is in Simplified Chinese. Matching Chinese labels are shown in parentheses below.

## Getting Started

### 1. Enable Developer Mode on the monitor

1. Using the monitor remote, open **Settings → About** (设置 → 关于), highlight **Product Model** (产品型号), and press the OK button **5–7 times** until "You are now a developer" (您已处于开发者模式) appears.
2. Go back to **Settings → Account & Security** (设置 → 账号与安全) and set **ADB debugging** (ADB 调试) to **Allow** (允许).
3. Make sure the monitor and your computer are connected to the same local network.

### 2. Download and install

1. Download the latest `MiDisplay-*-macOS.zip` from [Releases](https://github.com/mokeryes/MiDisplay/releases), unzip it, drag `MiDisplay.app` into **Applications**, and open it (`adb` and the companion APK are pre-bundled—no terminal commands required; existing MonitorSwitch settings migrate automatically).
2. If macOS blocks the first launch, go to **System Settings → Privacy & Security** and click **Open Anyway** at the bottom.

<details>
<summary>Windows installation steps</summary>

1. If using Wireless ADB or one-click Bluetooth setup, install `adb` (`winget install Google.PlatformTools` or [Android platform-tools](https://developer.android.com/tools/releases/platform-tools)).
2. Download and run `MiDisplay-*-Windows-x64-Setup.exe` from [Releases](https://github.com/mokeryes/MiDisplay/releases).
3. Open Settings to connect via Bluetooth (BLE) or Wireless ADB; choose **Always allow** (始终允许) on the monitor when prompted.

</details>

### 3. Configure the monitor via ADB

1. On first launch, MiDisplay guides you through Local Network, Bluetooth, and Accessibility permissions in one place and automatically scans your LAN—click the discovered **monitor IP** (or type it manually).
2. Click **Enable Bluetooth via ADB** (通过 ADB 一键启用蓝牙).
3. When the authorization prompt appears on the monitor, select **Always allow** (始终允许) with the remote; click **Allow** on macOS permission prompts.
4. Once automatic pairing and saving complete, click **Finish Setup** (完成设置).

From now on, MiDisplay controls the monitor over low-latency Bluetooth—you can even turn off Wi-Fi on the monitor.

<details>
<summary>Want an AI coding agent to handle steps 2 & 3 for you?</summary>

After finishing step 1, send this to Claude Code, Codex, or another coding agent:

```text
Follow https://github.com/mokeryes/MiDisplay/blob/main/docs/AGENT-SETUP.md
to install and set up MiDisplay for me. My monitor's IP is <MONITOR IP>.
```

</details>

## Everyday Use

| Goal | How |
|---|---|
| Open control panel | Click the MiDisplay icon in the macOS menu bar (or Windows system tray) |
| Switch input source (with multi-monitor sync) | Click `DP` / `HDMI 1` / `HDMI 2` / `USB-C` (enable **多屏同步** to switch all monitors together) |
| Real-time step dimming & volume | Drag sliders or press keyboard brightness/volume keys for instant real-time step dimming; click the speaker button to mute |
| Switch picture mode & local dimming | Expand **画面与控光** in the panel to toggle Standard / Game / Movie and local dimming levels |
| Keyboard keys, global hotkeys & launch at login | Media key capture is enabled by default on first launch; customize or record global input hotkeys in Settings → **通用与快捷键** |
| Turn individual screens off or on | Use **屏幕开关** at the bottom of the panel (macOS) |
| Add & identify multiple monitors | Open Settings → **显示器**, click `+` to add, and click **识别屏幕** to identify physical screens |

## Technical Support & Documentation

For troubleshooting, USB installation without ADB, supported models, architecture details, and building from source, see **[Technical Documentation & Support (docs/TECHNICAL.md)](docs/TECHNICAL.md)** (in Chinese).

Released under the [MIT](LICENSE) license. Special thanks to [Mimonitor_Toolbox](https://github.com/YiHoooong/Mimonitor_Toolbox).
