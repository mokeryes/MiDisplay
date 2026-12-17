<div align="center">
  <img src="Assets/Logo.png" alt="MiDisplay Logo" width="120" height="120">
  <h1>MiDisplay</h1>
  <p>
    An open-source cross-platform multi-display control &amp; multi-device synergy hub (macOS &amp; Windows) —<br>
    Control any DDC/CI external monitor (brightness, volume &amp; input source), align single- or multi-PC displays with millimeter-level optical calibration, cross keyboards &amp; mice seamlessly without hardware KVMs, and drag-and-drop unlimited files in parallel,<br>
    while retaining full wireless BLE + ADB hardware control enhancements for the <strong>Redmi Display G Pro 27U</strong>.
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

  <br>

  <p align="center">
    <img src="docs/images/macos-panel.png" alt="MiDisplay Control Panel" width="340" valign="top">
    &nbsp;&nbsp;
    <img src="docs/images/macos-context-menu.png" alt="MiDisplay Right-Click Module Toggles" width="236" valign="top">
  </p>

  <p>
    <sub>Evolved from the foundational open-source work of <a href="https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch">MonitorSwitch</a> &amp; <a href="https://github.com/YiHoooong/Mimonitor_Toolbox">Mimonitor_Toolbox</a> · <a href="#acknowledgments">Acknowledgments &amp; References</a></sub>
  </p>
</div>

---

> The app UI is currently in Simplified Chinese. Matching Chinese labels are included in parentheses below for easy reference.

## Core Capabilities

Designed around three everyday desktop workflows with a monochrome Smoked Obsidian Liquid Glass aesthetic and zero third-party trademark graphics:

### 1. Universal External Monitor Control (DDC/CI Out of the Box + Smart Display Enhancements)

- **Standard DDC/CI Hardware Control**: Native support for brightness, speaker volume, and video input switching on any DDC/CI-compatible external monitor (macOS IOKit/DDC and Windows `dxva2` Monitor Configuration API)—no smart monitor required.
- **Native Keyboard Media Keys & Display Power**: Adjust whichever monitor your cursor is on using native brightness/volume keys with flicker-free debounced writes; supports multi-monitor synchronized input switching, customizable global hotkeys, per-display soft power toggles (with automatic MacBook built-in recovery if all external screens are unplugged), and one-click **重建显示拓扑** (Rebuild Display Topology) on macOS to revive dual-4K signal loss without replugging cables.
- **Redmi Display G Pro 27U Enhanced Wireless Tier**: Pre-bundles universal `adb` and the multi-host `MiDisplayBLE.apk` companion service—supporting dual-channel BLE (offline direct control, up to 4 concurrent hosts) + Wireless ADB latency routing, Standard / Game / Movie picture modes, 4-level MiniLED local dimming, silent volume OSD suppression, hold-3s `0%` true-black backlight off, and monochrome desktop-silhouette port attribution badges (zero third-party trademarks).
- **Off-Host Split-Screen Protection**: When sharing monitors across computers, a screen switched to another host is automatically soft-disconnected from the local OS topology—eliminating ghost-screen pointer drift and invisible windows—and restored immediately upon switching back.

### 2. Single-PC Multi-Monitor — Zero-Permission Optical Screen Calibration

- **Zero-TCC Standalone Calibration (macOS)**: No Accessibility, Bluetooth, or Local Network permission is required. Open Settings and click **校准屏幕** (Calibrate Screens) to enter full-screen optical ruler mode—drag shared screen seams directly with laser alignment guides, press `ESC` once (intercepted cleanly) or click the top **完成** (Done) pill to finish, including full **iPad Sidecar** support.
- **Independent Persistent Workspace**: Physical millimeter offsets are persisted independently (`display_workspace.json` on macOS / dedicated registry storage on Windows), surviving standalone restarts and peer unpairing with 100% fidelity. Built-in 12s sleep / 8s wake topology freeze prevents transient OS wake snapshots from collapsing your calibrated layout.

### 3. Multi-PC Multi-Monitor Synergy (`Mac ↔ Windows` / `Mac ↔ Mac` / `Windows ↔ Windows`)

- **Soft KVM Seamless Cursor & Keyboard Crossing**: Hold the trigger shortcut (`⌃+⌘` on macOS / `Ctrl+Alt` on Windows) to glide effortlessly across calibrated physical seams with matching optical edge guides. Supports both heterogeneous (`Mac ↔ Windows` automatic modifier mapping) and homogeneous (`Mac ↔ Mac`, `Windows ↔ Windows` native modifier passthrough) pairings.
- **Zero Local Interference & System Hardening**: Local clicks or file drags on the source machine while armed cleanly strip/neutralize trigger modifiers (no accidental Finder right-click menus or Windows Ctrl-wheel zoom). The Windows engine features automatic UAC secure-desktop cursor escape, a 2.5ms high-resolution `WaitableTimer` loop, and single-UAC elevated startup registration.
- **Bidirectional Parallel File Transfer (Drag-and-Drop + Copy/Paste)**:
  - **Cross-Device Drag-and-Drop**: Drag files or folders on the source machine, hold the trigger shortcut to cross into the peer display, and drop directly into the destination folder (non-destructive copy, with cancel-on-return and automatic fallback-folder notification).
  - **Concurrent Multi-Stream Transfers & Pause/Resume**: Send small files concurrently while a large transfer is in progress without interrupting it. The floating transfer capsule and menu bar show live per-stream progress, speed/ETA, and individual **Pause / Resume / Cancel** controls.
  - **Zero-Overwrite Atomic Finalization**: Protects against subdirectory and case-folded filename collisions on both platforms with native no-overwrite atomic renames (`MoveFileExW(..., 0)` on Windows / `renamex_np(..., RENAME_EXCL)` on macOS) and desensitized `[XFER]` lifecycle logs.

---

## Supported Platforms & Devices

| Scope | Devices / Environments | Status |
|---|---|---|
| **Operating Systems** | `macOS 13.0+` (Apple Silicon & Intel Universal)<br>`Windows 10 1809+ / Windows 11` (x64) | Verified |
| **Universal External Monitors** | Any DDC/CI-compatible external monitor (brightness / volume / input) | Out of the Box |
| **Standalone Optical Calibration** | Single-PC multi-monitor setups (including macOS + iPad Sidecar, up to 16 displays) | Zero-TCC Out of the Box |
| **Multi-PC Synergy** | `Mac ↔ Windows`, `Mac ↔ Mac`, `Windows ↔ Windows` over LAN | Verified |
| **Smart Monitor Wireless Tier** | **Redmi Display G Pro 27U** (2025 160Hz / 2026 144Hz, BLE + Wireless ADB) | Full Enhanced Support |

---

## Zero-Popup Just-In-Time (JIT) Permissions

MiDisplay launches with **zero upfront permission prompts**—no automatic LAN scanning, no Bluetooth popup, and no Accessibility lock screen on cold start. Panel control and standalone multi-monitor calibration work out of the box. Permissions are requested only when you opt into the corresponding feature:

| macOS Permission | Requested Only When | Purpose |
|---|---|---|
| **Accessibility** (named **设备控制和数据访问** in macOS 27 Simplified Chinese) | Enabling keyboard brightness/volume capture, global hotkeys, or Soft KVM cursor crossing | Intercept media/global hotkeys and forward cross-device keyboard/mouse events. |
| **Local Network** | Starting LAN peer discovery/pairing or scanning for Wireless ADB smart monitors | Discover and connect to peer hosts or smart monitors on the same LAN. |
| **Bluetooth** | Enabling Redmi Display G Pro 27U offline BLE control | Communicate with the monitor over Bluetooth Low Energy. |

> [!NOTE]
> **Stable Code Signing (macOS)**: Official macOS releases use a stable team-anchored Designated Requirement (zero `cdhash`), preserving granted macOS permissions automatically across in-app updates and `.pkg` upgrades.

---

## Quick Start

### 1. Download & Install

- **macOS**: Download the latest `MiDisplay-*-macOS.pkg` from [Releases](https://github.com/mokeryes/MiDisplay/releases) and double-click to install or upgrade in place (**no need to uninstall the previous version**; a portable `MiDisplay-*-macOS.zip` is also available). If macOS warns about an unverified developer on first launch, click **Open Anyway** in **System Settings → Privacy & Security** or run `xattr -cr /Applications/MiDisplay.app`. Future updates install in place from **设置 → 通用与快捷键 → 软件更新**.
- **Windows**: Download and run `MiDisplay-*-Windows-x64-Setup.exe` from [Releases](https://github.com/mokeryes/MiDisplay/releases) (per-user install, no UAC prompt, supports in-place upgrade; portable `MiDisplay-*-Windows-x64.zip` also provided—both pre-bundle Windows App SDK, VC++ Runtime, official `adb.exe`, and `MiDisplayBLE.apk`). See [Windows Guide](windows/README.md) for details.

### 2. Get Started by Workflow

#### A. Universal Monitor Control & Standalone Calibration
1. Left-click the MiDisplay icon in the menu bar / system tray to open the control panel instantaneously; right-click to toggle optional modules.
2. On multi-monitor setups, open **设置 → 双机协同** and click **校准屏幕** (Calibrate Screens) to drag physical seams against optical guides; press `ESC` or click **完成** (Done) to save permanently to your local workspace.

#### B. Multi-PC Synergy (Soft KVM & Parallel File Transfer)
1. Ensure both computers are on the same LAN (wired or Wi-Fi without AP isolation), open **设置 → 双机协同**, discover and pair your peer with one-click encrypted trust approval.
2. Enter **校准屏幕** to align cross-host seams and click **完成**.
3. Hold the trigger shortcut (`⌃+⌘` on macOS / `Ctrl+Alt` on Windows) to cross into the peer machine, or hold it while dragging files/folders to copy straight into the peer folder under your cursor. Use the floating capsule or menu bar to pause, resume, or cancel individual concurrent transfers.

<p align="center">
  <img src="docs/images/macos-settings.png" alt="MiDisplay Settings" width="720">
</p>

<details>
<summary>C. Redmi Display G Pro 27U Wireless BLE / ADB Setup (Optional)</summary>

> **LAN Requirement**: Keep the monitor and computer on the same LAN (no Guest Network or AP isolation) during initial pairing. Because wireless control runs over Wi-Fi ADB or BLE, minor wireless response latency is expected.

1. On the monitor, go to **Settings → About** (设置 → 关于), highlight **Product Model** (产品型号), and press OK **5–7 times** to enable Developer Mode; then enable **ADB debugging** under **Settings → Account & Security**.
2. In MiDisplay **设置 → 显示器**, select your external monitor, scan for the monitor IP, and bind it (drag IP pills between screens if multi-monitor mapping is swapped).
3. Enable **无线 ADB** (accept **Always allow** on the monitor), then enable **蓝牙（BLE）** and choose **通过 ADB 一键配置（推荐）** to deploy the multi-host service and pair. Once paired, BLE continues working even with monitor Wi-Fi turned off.

You can also delegate setup to an AI coding assistant:

```text
Follow https://github.com/mokeryes/MiDisplay/blob/main/docs/AGENT-SETUP.md
to install and set up MiDisplay for me. My monitor's IP is <MONITOR IP>.
```

</details>

---

## Everyday Quick Reference

| Action | How |
|---|---|
| **Open panel / toggle modules** | Left-click menu bar / tray icon; right-click to show or hide optional modules |
| **Optical screen calibration** | Click **校准屏幕** in Settings → drag shared seams with laser guides → press `ESC` or click **完成** |
| **Soft KVM cursor crossing** | Hold trigger (`⌃+⌘` on macOS / `Ctrl+Alt` on Windows) across seams; local source drags remain untouched |
| **Parallel file transfer** | Drag files + hold trigger across screens and drop into target folder, or copy/paste; pause/resume/cancel each stream from capsule or menu bar |
| **Brightness, volume & blackout** | Drag sliders or press keyboard media keys; smart monitors support holding brightness-down 3s at `1%` for `0%` true-black sleep |
| **Fix swapped mapping / dark 4K** | Click **`⇄ 互换对应`** to swap dual monitors; click **重建显示拓扑** on macOS to revive dark dual-4K outputs |

---

## FAQ & Deeper Documentation

- **macOS warns "unverified developer" or "damaged" on first launch?**
  As an open-source personal project without paid Apple notarization, click **Open Anyway** once in **System Settings → Privacy & Security**, or run `xattr -cr /Applications/MiDisplay.app`.
- **Keyboard media keys or Soft KVM don't respond?**
  Verify `MiDisplay` is enabled under **System Settings → Privacy & Security → Accessibility** (**设备控制和数据访问** on macOS 27 Simplified Chinese). On Windows, enable elevated startup in Settings if you need to control elevated admin windows.
- **Does unpairing or rebooting erase my standalone multi-monitor calibration?**
  No. Local millimeter offsets are persisted in an independent workspace store and remain intact across standalone reboots and peer unpairing.

More documentation:
- [Technical Documentation & Troubleshooting (docs/TECHNICAL.md)](docs/TECHNICAL.md) (Chinese)
- [Windows Guide & Build Instructions (windows/README.md)](windows/README.md) (Chinese)

<a id="acknowledgments"></a>

## Acknowledgments & Technical References

> The early Redmi G Pro 27U hardware protocols, register-write pipelines, and cross-platform dual-transport architecture were pioneered by upstream open-source authors; **MiDisplay** has since evolved into a universal multi-display control and multi-device synergy hub with optical calibration, Soft KVM, parallel file transfer, and visual refinement. In the spirit of academic citation, we formally acknowledge the following foundational projects and their core technical contributions:

- **`[1]` HanHan666666. *MonitorSwitch: Redmi G Pro 27U Control Utility (`redmi-g-pro-27u-monitorswitch`)*. GitHub Repository, MIT License.**
  <https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch>
  - **Citation & Lineage**: Originally forked from this repository, inheriting its cross-platform architecture (macOS SwiftUI menu bar app + Windows C++/WinRT & WinUI 3 tray app + pure-Java Android sideloaded companion service) and original engineering breakthroughs:
    - **Offline BLE Control Protocol & Companion Service (`com.monitorswitch.ble`)**: Custom GATT service (`7E3A0001-9B4C-4F12-A8D5-6C1E2B3A4D00`) without system pairing popups, application-layer `AUTH <token>` auth, GATT Notify sync, and one-click ADB provisioning;
    - **`VolDirectTool` System-Level Direct Volume Control**: Launches `app_process` via `TvService` to invoke `AudioManager.setStreamVolume` from a `system` context obtained via `ActivityThread.systemMain()`;
    - **Dual-Channel BLE + Wireless ADB Latency Routing & Failover**, together with native keyboard media-key interception and key-repeat acceleration state machines.

- **`[2]` YiHoooong. *Mimonitor_Toolbox: Redmi G Pro 27U Monitor Toolbox*. GitHub Repository, MIT License.**
  <https://github.com/YiHoooong/Mimonitor_Toolbox>
  - **Citation & Underlying Hardware Provenance** (also cited as the hardware reverse-engineering foundation of `[1]`):
    - **MTK Hardware Register Direct-Write Tool (`MtkDirectTool.jar`) & Backlight/Dimming Pipeline**: Established the three-step pipeline (`g_disp__disp_back_light` / `g_video__vid_local_dimming` direct write → `PIC_MODE_CHANGED` broadcast → `settings` persistence) and SDR / HDR picture-mode slot mappings;
    - **Xiaomi TV `TvService` (`mitv.internal.ITvService`) Privileged Command Convention & Input-Switching Protocol**: Non-root command execution via `service call TvService 3` with `${IFS}` encoding and `EXTSRC_PLAY` port mappings (`HDMI1=23, HDMI2=24, DP=29, USB-C=30`);
    - **`AdbGuardian` Monitor-Side Keep-Alive & STR Wakeup Practices**: Stub `AccessibilityService` elevation, `mitv.action.STR_BOOT_COMPLETED` handling, `persist.appcontrol_w_mask`, and `AlarmManager` fallback wakeup.

- **`[3]` Google LLC. *Android SDK Platform-Tools (`adb`)*. Apache License 2.0.**
  <https://developer.android.com/tools/releases/platform-tools>
  - **Citation**: Both macOS and Windows packages bundle official `adb` for LAN smart-monitor discovery, one-click initial BLE deployment, and Wi-Fi failover transport.

## License

Released under the [MIT License](LICENSE), retaining all original copyright and license notices for upstream project `[1]` and bundled components `[2]` (MIT License) and `[3]` (Apache License 2.0).
