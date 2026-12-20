<div align="center">
  <img src="Assets/Logo.png" alt="MiDisplay Logo" width="96" height="96">
  <h1>MiDisplay</h1>
  <p>
    <strong>All your screens, as one.</strong><br>
    Optical display alignment, seamless control, and effortless sharing—across one computer or many.<br>
    Native for macOS and Windows.
  </p>

  <p>
    <a href="https://github.com/mokeryes/MiDisplay/releases"><img src="https://img.shields.io/github/v/release/mokeryes/MiDisplay?style=flat-square&color=10B981&labelColor=111113" alt="Latest Release"></a>
    <a href="https://github.com/mokeryes/MiDisplay/releases"><img src="https://img.shields.io/badge/macOS-13%2B%20Universal-242428?style=flat-square&labelColor=111113" alt="macOS 13+ Universal"></a>
    <a href="https://github.com/mokeryes/MiDisplay/releases"><img src="https://img.shields.io/badge/Windows-10%2F11%20x64-242428?style=flat-square&labelColor=111113" alt="Windows 10/11 x64"></a>
    <a href="LICENSE"><img src="https://img.shields.io/badge/License-MITNC--1.0-242428?style=flat-square&labelColor=111113" alt="License: MITNC-1.0"></a>
  </p>

  <p>
    <a href="README.md">简体中文</a> | <strong>English</strong>
  </p>
</div>

https://github.com/user-attachments/assets/5db0cec9-522e-463a-8e85-4aed2f39e9a8

---

### Screen Calibration

**Aligned by sight, right on the glass.**

Leave thumbnail guesswork behind. Bring up full-screen optical rulers and live laser guides, then drag directly along your physical bezels until the lines meet—whether every display is on one computer (including iPad Sidecar) or spread across Mac and Windows. Zero macOS permissions required, and your layout stays put across reboots and unpairing.

<p align="center">
  <img src="docs/images/macos-synergy-layout.png" alt="MiDisplay screen arrangement and multi-device synergy" width="720">
</p>

---

### Shared Keyboard & Mouse

**One set of inputs, across every screen.**

Hold the trigger shortcut (`⌃+⌘` on macOS / `Ctrl+Alt` on Windows) and glide straight across your calibrated edge into the next computer. Works with `Mac ↔ Windows`, `Mac ↔ Mac`, and `Windows ↔ Windows`—adapting shortcuts across platforms, passing them natively between matching systems, and never interfering with local clicks or drags.

---

### Shared Clipboard

**Copy here. Paste there.**

Text, screenshots, files, and folders—copy on one machine and paste straight onto the other. Instant over your local network, with nothing touching the cloud.

---

### File Drag & Drop

**Drag across. Drop right in.**

Grab a file or an entire folder, hold the trigger shortcut, glide across the bezel, and drop it straight into any folder or chat window on the other computer. Run multiple transfers in parallel, pause or cancel individually, and never overwrite existing files on name conflicts.

---

### External Display Control

**Brightness, volume, and inputs—always within reach.**

Native control for any DDC/CI external monitor, with keyboard media keys following your cursor automatically. On shared multi-host monitors, screens switched to another computer step aside cleanly so your pointer never gets lost. Full wireless support for **Redmi Display G Pro 27U** (offline Bluetooth, picture modes, and MiniLED local dimming) is built right in.

<p align="center">
  <img src="docs/images/macos-panel.png" alt="MiDisplay macOS Control Panel" height="420">
  &nbsp;&nbsp;&nbsp;
  <img src="docs/images/windows-panel.png" alt="MiDisplay Windows Control Panel" height="420">
</p>

---

## Get Started

> The app UI is currently in Simplified Chinese.

- **macOS (13.0+, Apple Silicon & Intel)**: Download `MiDisplay-*-macOS.pkg` from [Releases](https://github.com/mokeryes/MiDisplay/releases) and double-click to install or upgrade in place (portable `.zip` also provided). Launches with zero blocking permission prompts; macOS only asks when you enable media keys, LAN synergy, or Bluetooth display control.
- **Windows (10 / 11 x64)**: Download `MiDisplay-*-Windows-x64-Setup.exe` from [Releases](https://github.com/mokeryes/MiDisplay/releases) (no admin rights required; portable `.zip` also included). See [Windows Guide](windows/README.md).

<details>
<summary>Redmi Display G Pro 27U Wireless Setup (Optional)</summary>

1. On the monitor, open **Settings → About**, press OK on **Product Model** 5–7 times to unlock Developer Mode, then enable **ADB debugging** under **Settings → Account & Security**.
2. In MiDisplay **设置 → 显示器**, select your display and click **扫描 IP** (Scan IP) to bind it.
3. Enable **无线 ADB** (accept **Always allow** on the monitor), then turn on **蓝牙（BLE）→ 通过 ADB 一键配置（推荐）**. Once paired, Bluetooth works even without monitor Wi-Fi.

<p align="center">
  <img src="docs/images/windows-settings.png" alt="MiDisplay monitor settings" width="660">
</p>

Or let an AI coding assistant set it up for you:

```text
Follow https://github.com/mokeryes/MiDisplay/blob/main/docs/AGENT-SETUP.md
to install and set up MiDisplay for me. My monitor's IP is <MONITOR IP>.
```

</details>

---

## FAQ

- **macOS says "unverified developer" on first launch?**
  Click **Open Anyway** once in **System Settings → Privacy & Security**, or run `xattr -cr /Applications/MiDisplay.app`.
- **Keyboard media keys or shared input not responding?**
  Enable `MiDisplay` under **Accessibility** (**设备控制和数据访问** in macOS 27 Simplified Chinese). On Windows, turn on elevated startup in Settings to interact with admin windows.
- **Can't discover the other computer?**
  Make sure both machines are on the same LAN without AP isolation, and allow MiDisplay through Windows Private firewall rules.

More documentation: [Windows Guide](windows/README.md) · [Technical Docs & Build Guide](docs/TECHNICAL.md)

---

<a id="acknowledgments"></a>

## Acknowledgments & License

Built upon the work of these open-source projects (see [Technical Docs](docs/TECHNICAL.md#技术溯源与参考文献) for detailed protocol citations):

- [MonitorSwitch](https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch) (HanHan666666 · MIT): Original upstream foundation, offline BLE companion service, and direct volume control.
- [Mimonitor_Toolbox](https://github.com/YiHoooong/Mimonitor_Toolbox) (YiHoooong · MIT): Foundational Redmi G Pro 27U backlight, dimming, input-switching, and keep-alive control.
- [Android SDK Platform-Tools (`adb`)](https://developer.android.com/tools/releases/platform-tools) (Google LLC · Apache-2.0): Bundled for smart-monitor discovery and initial Bluetooth setup.

Licensed under the [MITNC-1.0 (MIT + NO CLAUDE License)](LICENSE) (Source-Available, `LicenseRef-MITNC-1.0`). Upstream and bundled third-party license notices are preserved in [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).
