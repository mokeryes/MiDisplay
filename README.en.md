<div align="center">
  <img src="Assets/Logo.png" alt="MiDisplay Logo" width="104" height="104">
  <h1>MiDisplay</h1>
  <p>
    <strong>A brand-new way to align your multi-monitor desk—right on the real bezels, whether every screen belongs to one computer or spans multiple devices.</strong><br>
    Includes cross-device mouse &amp; keyboard crossing, parallel drag-and-drop file transfer, and universal external monitor control—native for macOS and Windows.
  </p>

  <p>
    <a href="https://github.com/mokeryes/MiDisplay/releases"><img src="https://img.shields.io/github/v/release/mokeryes/MiDisplay?style=flat-square&color=10B981&labelColor=111113" alt="Latest Release"></a>
    <a href="https://github.com/mokeryes/MiDisplay/releases"><img src="https://img.shields.io/badge/macOS-13%2B%20Universal-242428?style=flat-square&labelColor=111113" alt="macOS 13+ Universal"></a>
    <a href="https://github.com/mokeryes/MiDisplay/releases"><img src="https://img.shields.io/badge/Windows-10%2F11%20x64-242428?style=flat-square&labelColor=111113" alt="Windows 10/11 x64"></a>
    <a href="LICENSE"><img src="https://img.shields.io/github/license/mokeryes/MiDisplay?style=flat-square&color=242428&labelColor=111113" alt="License"></a>
  </p>

  <p>
    <a href="README.md">简体中文</a> | <strong>English</strong>
  </p>

  <p>
    <sub>Evolved from <a href="https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch">MonitorSwitch</a> and <a href="https://github.com/YiHoooong/Mimonitor_Toolbox">Mimonitor_Toolbox</a> · <a href="#acknowledgments">Acknowledgments</a></sub>
  </p>
</div>

https://github.com/user-attachments/assets/5db0cec9-522e-463a-8e85-4aed2f39e9a8

<p align="center">
  <sub>Real desk capture (1080p): live optical laser alignment across a vertical Windows 11 monitor, horizontal macOS 4K monitor, iPad Sidecar, and MacBook Pro—what you see is what you get.</sub>
</p>

> The app UI is currently in Simplified Chinese. Matching Chinese labels are included in parentheses below for quick reference.

---

## Why MiDisplay?

### 1. A New Way to Align Screens—One Interaction for Single-PC and Multi-PC Desks

Anyone with multiple displays knows the guesswork of dragging tiny rectangles in OS display settings, closing the window, testing whether the pointer jumps up or down across the bezel, and repeating until you give up—and if your desk mixes a Mac and a Windows PC, there isn't even a shared canvas to align.

MiDisplay replaces guesswork with direct optical alignment:

- **Align directly on the physical bezels**: Click **校准屏幕** (Calibrate Screens) to bring up full-screen optical rulers and live laser guides stretching across every screen. Drag along the real edge until the lines meet—release and you're done.
- **Works standalone on a single computer**: Calibrate laptops with external displays, mixed portrait/landscape monitors, and even **Mac + iPad Sidecar**. On macOS, **zero system permissions are required**, and your arrangement stays intact across reboots, sleep/wake cycles, and unpairing.
- **Extends seamlessly across computers**: Running macOS and Windows side by side (or two Macs / two Windows PCs)? Use the exact same optical alignment to line up cross-device screens to the millimeter—the calibrated edge immediately becomes your seamless boundary for cursor crossing and file drops.

<p align="center">
  <img src="docs/images/macos-synergy-layout.png" alt="MiDisplay fused display arrangement canvas and synergy settings" width="740">
</p>
<p align="center">
  <sub>Fused display arrangement canvas: see every local and peer display, cross-host seam, and live link status in one glance.</sub>
</p>

---

### 2. Once Aligned, Multiple Computers Feel Like One

With your desk aligned, cross-device workflow works naturally over your local network (`Mac ↔ Windows`, `Mac ↔ Mac`, or `Windows ↔ Windows`):

- **Effortless Cursor & Keyboard Crossing**: Hold the trigger shortcut (`⌃+⌘` on macOS / `Ctrl+Alt` on Windows) and glide straight across the calibrated edge into your other computer. Cross-OS pairings adapt modifier keys automatically, same-OS pairings pass shortcuts natively, and local clicks or file drags stay completely untouched.
- **Parallel Drag-and-Drop & Copy/Paste File Transfer**: Drag files or folders across the screen while holding the trigger shortcut and drop them directly into the destination folder (regular copy/paste works too). Send multiple transfers in parallel without blocking large files, pause/resume/cancel individual streams from the floating capsule, and never overwrite existing files on name collisions.

---

### 3. Effortless External Monitor Control (Native on Both Platforms)

<p align="center">
  <img src="docs/images/macos-panel.png" alt="MiDisplay macOS Control Panel" height="440">
  &nbsp;&nbsp;&nbsp;
  <img src="docs/images/windows-panel.png" alt="MiDisplay Windows Control Panel" height="440">
</p>
<p align="center">
  <sub>Left: macOS Light Control Panel　|　Right: Windows Dark Control Panel (both adapt automatically to system Light/Dark appearance)</sub>
</p>

- **Universal External Monitor Control**: Adjust brightness, volume, and video input on any DDC/CI-compatible external monitor right out of the box. Keyboard brightness and volume keys automatically target whichever display your cursor is on. Includes synchronized multi-display input switching, custom hotkeys, per-display soft power toggles (with automatic laptop screen recovery if all external screens are unplugged), and one-click display topology recovery on macOS.
- **No Ghost Screens on Shared Monitors**: When two computers share displays, switching a monitor to the other computer temporarily hides it from your local desktop so your cursor and windows never wander onto an unseen screen—and restores your layout the moment you switch back.
- **Enhanced Wireless Support for Redmi Display G Pro 27U**: Pre-bundles all required components for offline Bluetooth control (up to 4 hosts concurrently without kicking each other off) + Wi-Fi dual-channel routing, Standard / Game / Movie picture modes, 4-level MiniLED local dimming, silent volume OSD suppression, hold-3s true-black sleep, and monochrome desktop-silhouette input badges.

---

## Quick Start

### 1. Download & Install (In-Place Upgrade Friendly)

- **macOS (13.0+, Apple Silicon & Intel Universal)**: Download `MiDisplay-*-macOS.pkg` from [Releases](https://github.com/mokeryes/MiDisplay/releases) and double-click to install or upgrade directly (no uninstall needed; a portable `.zip` is also available). Future updates install in place under **设置 → 通用与快捷键 → 软件更新**, preserving your macOS permissions automatically.
- **Windows (10 / 11 x64)**: Download `MiDisplay-*-Windows-x64-Setup.exe` from [Releases](https://github.com/mokeryes/MiDisplay/releases) (no admin rights required, supports in-place upgrades; portable `.zip` also included with zero external dependencies). See the [Windows Guide](windows/README.md) for details.

### 2. Zero Upfront Permission Popups

MiDisplay launches cleanly with **no blocking permission walls**—external monitor control and standalone multi-monitor calibration work immediately. macOS only asks for a specific permission when you turn on the feature that needs it:

| Feature | Permission Needed (macOS only) |
|---|---|
| Keyboard brightness/volume keys, global hotkeys, cross-device cursor | **Accessibility** (**设备控制和数据访问** in macOS 27 Simplified Chinese) |
| LAN peer discovery or wireless smart monitor scan | **Local Network** |
| Redmi Display G Pro 27U offline Bluetooth control | **Bluetooth** |

### 3. Get Going in Three Steps

- **Calibrate a Multi-Monitor Desk**: Open Settings from the menu bar / tray icon → click **校准屏幕** (Calibrate Screens) → drag along shared bezels until the laser lines align → press `ESC` or click **完成** (Done).
- **Connect Two Computers**: Make sure both machines are on the same LAN (without guest/AP isolation) → pair with one click under **双机协同** (Synergy) → align the seam once → hold `⌃+⌘` (macOS) or `Ctrl+Alt` (Windows) to cross screens or drag files over.
- **Everyday Monitor Control**: Left-click the menu bar / tray icon to open the control panel instantly; right-click to hide or show optional modules.

<details>
<summary>Optional: Redmi Display G Pro 27U Wireless Bluetooth / Wi-Fi Setup</summary>

1. On the monitor, open **Settings → About** (设置 → 关于), highlight **Product Model** (产品型号), and press OK **5–7 times** to unlock Developer Mode; then enable **ADB debugging** under **Settings → Account & Security** (with the monitor on the same LAN as your computer).
2. In MiDisplay **设置 → 显示器**, select your external screen and click **扫描 IP** (Scan IP) to bind the monitor (drag IP pills between screens if multi-monitor mapping is swapped).
3. Enable **无线 ADB** (choose **Always allow** on the monitor), then enable **蓝牙（BLE）→ 通过 ADB 一键配置（推荐）** to complete setup. Once paired, Bluetooth keeps working even if monitor Wi-Fi is turned off.

<p align="center">
  <img src="docs/images/windows-settings.png" alt="MiDisplay monitor and wireless setup page" width="680">
</p>

You can also hand setup to an AI coding assistant:

```text
Follow https://github.com/mokeryes/MiDisplay/blob/main/docs/AGENT-SETUP.md
to install and set up MiDisplay for me. My monitor's IP is <MONITOR IP>.
```

</details>

---

## FAQ

- **macOS says "unverified developer" or "app is damaged" on first launch?**
  As an independent open-source project without paid Apple notarization, click **Open Anyway** once under **System Settings → Privacy & Security**, or run `xattr -cr /Applications/MiDisplay.app` in Terminal.
- **Will rebooting, waking from sleep, or unpairing erase my screen calibration?**
  No. Your local multi-monitor arrangement is saved independently and preserved across sleep/wake, restarts, and unpairing.
- **Keyboard media keys or cross-device cursor aren't responding?**
  On macOS, confirm `MiDisplay` is enabled under **Accessibility** (**设备控制和数据访问** on macOS 27 Simplified Chinese). On Windows, enable elevated startup in Settings if you need to control elevated admin windows (such as Task Manager).
- **Can't find the other computer on LAN?**
  Ensure both computers are on the same local network with AP/client isolation disabled; on Windows, allow MiDisplay through Private network firewall rules.

For architecture internals, deep troubleshooting, USB installation, or building from source:
- [Windows Guide (windows/README.md)](windows/README.md) (Chinese)
- [Technical Documentation & Troubleshooting (docs/TECHNICAL.md)](docs/TECHNICAL.md) (Chinese)

---

<a id="acknowledgments"></a>

## Acknowledgments & License

MiDisplay evolved from the pioneering work of the following open-source projects (see [Technical Documentation · References](docs/TECHNICAL.md#技术溯源与参考文献) for full protocol- and hardware-level citations):

- **[MonitorSwitch](https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch)** (HanHan666666, MIT License): Original upstream repository providing the cross-platform foundation, offline BLE companion service, and direct system-level volume control.
- **[Mimonitor_Toolbox](https://github.com/YiHoooong/Mimonitor_Toolbox)** (YiHoooong, MIT License): Foundational hardware control work for Redmi Display G Pro 27U backlight/dimming control, input switching, and standby keep-alive.
- **[Android SDK Platform-Tools (`adb`)](https://developer.android.com/tools/releases/platform-tools)** (Google LLC, Apache License 2.0): Bundled for smart-monitor discovery and one-click initial Bluetooth service deployment.

Released under the [MIT License](LICENSE), retaining all original copyright and license notices for upstream projects and bundled components.
