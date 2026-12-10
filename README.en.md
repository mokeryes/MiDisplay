# MonitorSwitch

[简体中文](README.md) | **English**

Control your **Redmi G Pro 27U monitor** (2025 & 2026) right from your computer: switch inputs, adjust backlight and volume without reaching behind the monitor or looking for the remote.

<p align="center">
  <img src="screenshot-macos.png" alt="MonitorSwitch control panel" width="400">
</p>

> The app UI is in Simplified Chinese. Matching Chinese labels are shown in parentheses below.

## Getting Started

### 1. Enable Developer Mode on the monitor

1. Using the monitor remote, open **Settings → About** (设置 → 关于), highlight **Product Model** (产品型号), and press the OK button **5–7 times** until "You are now a developer" (您已处于开发者模式) appears.
2. Go back to **Settings → Account & Security** (设置 → 账号与安全) and set **ADB debugging** (ADB 调试) to **Allow** (允许).
3. Make sure the monitor and your computer are on the same network, then note the monitor's **IP address** from its network settings (e.g. `192.168.1.100`).

### 2. Download and install

1. Open Terminal on your Mac and install `adb`:

   ```bash
   brew install android-platform-tools
   ```

2. Download the latest `MonitorSwitch-*-macOS.zip` from [Releases](https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases), unzip it, drag `MonitorSwitch.app` into **Applications**, and open it.
3. If macOS blocks the first launch, go to **System Settings → Privacy & Security** and click **Open Anyway** at the bottom.

<details>
<summary>Windows installation steps</summary>

1. Install `adb`: run `winget install Google.PlatformTools` in Terminal, or download [Android platform-tools](https://developer.android.com/tools/releases/platform-tools).
2. Download and run `MonitorSwitch-*-Windows-x64-Setup.exe` from [Releases](https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases).
3. Launch the app, enter your monitor's **IP address**, and choose **Always allow** (始终允许) on the monitor when prompted.

</details>

### 3. Configure the monitor via ADB

1. In the first-launch setup window, enter the monitor's **IP address** under **Wireless ADB** (无线 ADB 通道).
2. Click **Enable Bluetooth via ADB** (通过 ADB 一键启用蓝牙) in the Bluetooth card above.
3. When the authorization prompt appears on the monitor, select **Always allow** (始终允许) with the remote; when macOS asks for Local Network and Bluetooth permissions, click **Allow**.
4. Once automatic setup finishes, click **Finish Setup** (完成设置) at the bottom right.

From now on, MonitorSwitch controls the monitor over Bluetooth—you can even turn off Wi-Fi on the monitor.

<details>
<summary>Want an AI coding agent to handle steps 2 & 3 for you?</summary>

After finishing step 1, send this to Claude Code, Codex, or another coding agent:

```text
Follow https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/blob/main/docs/AGENT-SETUP.md
to install and set up MonitorSwitch for me. My monitor's IP is <MONITOR IP>.
```

</details>

## Everyday Use

| Goal | How |
|---|---|
| Open control panel | Click the MonitorSwitch icon in the macOS menu bar (or Windows system tray) |
| Switch input source | Click `DP` / `HDMI 1` / `HDMI 2` / `USB-C` |
| Adjust backlight or volume | Drag the sliders, or click the speaker button to mute |
| Use keyboard brightness / volume keys | Click the gear icon → **通用与快捷键** and enable key capture (hold `Option` / `Alt` to adjust the computer itself) |
| Turn individual screens off or on | Use **屏幕开关** at the bottom of the panel (macOS) |
| Add a second monitor | Open Settings (齿轮图标) → **显示器**, click `+`, and repeat step 3 (macOS) |

## Technical Support & Documentation

For troubleshooting, USB installation without ADB, supported models, architecture details, and building from source, see **[Technical Documentation & Support (docs/TECHNICAL.md)](docs/TECHNICAL.md)** (in Chinese).

Released under the [MIT](LICENSE) license. Special thanks to [Mimonitor_Toolbox](https://github.com/YiHoooong/Mimonitor_Toolbox).
