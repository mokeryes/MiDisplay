<div align="center">
  <img src="Assets/Logo.png" alt="MiDisplay Logo" width="120" height="120">
  <h1>MiDisplay</h1>
  <p>
    A desktop control center crafted for the <strong>Redmi Display G Pro 27U</strong> —<br>
    Switch input sources, adjust backlight &amp; volume, and toggle picture modes &amp; MiniLED local dimming right from your computer, without reaching for the rear joystick or remote.
  </p>

  <p>
    <a href="https://github.com/mokeryes/MiDisplay/releases"><img src="https://img.shields.io/github/v/release/mokeryes/MiDisplay?style=flat-square&color=FF6900" alt="Latest Release"></a>
    <a href="https://github.com/mokeryes/MiDisplay/releases"><img src="https://img.shields.io/badge/macOS-13%2B%20Universal-0066FF?style=flat-square&logo=apple" alt="macOS 13+ Universal"></a>
    <a href="https://github.com/mokeryes/MiDisplay/releases"><img src="https://img.shields.io/badge/Windows-10%2F11%20x64-0078D4?style=flat-square&logo=windows" alt="Windows 10/11 x64"></a>
    <a href="LICENSE"><img src="https://img.shields.io/github/license/mokeryes/MiDisplay?style=flat-square" alt="License"></a>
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
    <sub>Built upon the foundational open-source work of <a href="https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch">MonitorSwitch</a> &amp; <a href="https://github.com/YiHoooong/Mimonitor_Toolbox">Mimonitor_Toolbox</a> · <a href="#acknowledgments">Acknowledgments &amp; References</a></sub>
  </p>
</div>

---

> The app UI is currently in Simplified Chinese. Matching Chinese labels are included in parentheses below for easy reference.

## ✨ Highlights

- **One-Click Input Switching (with Host OS Badges)**: Instantly switch between `DP` / `HDMI 1` / `HDMI 2`, automatically badging which port is connected to macOS or Windows, with multi-monitor synchronized switching and customizable global hotkeys (Soft KVM).
- **Off-Host Split-Screen Protection (Auto Soft-Disconnect & Instant Reconnect)**: When sharing dual monitors across two computers (e.g., one screen on Mac and one on Windows), a monitor switched to the other host is automatically soft-disconnected from the local OS topology—**completely eliminating ghost-screen cursor drift and hidden app windows**—and **0ms auto-reconnected** in its original portrait/landscape layout as soon as it switches back (with last-screen headless protection and automatic exit recovery; configurable in Settings).
- **Native Keyboard Brightness & Volume Keys**: Press your keyboard's brightness and volume keys to adjust monitor backlight and speakers. **Silently hides the monitor's built-in full-screen volume OSD by default** (can be re-enabled in Settings).
- **Picture Modes & MiniLED Local Dimming**: Switch between Standard / Game / Movie picture modes and MiniLED local dimming levels (Off / Low / Medium / High) directly from the panel.
- **Native Multi-Monitor & Smart Orientation Pairing**: Shortcuts automatically target whichever monitor your mouse cursor is on. Supports automatic portrait/landscape orientation pairing and cross-binding self-healing for dual identical monitors, visual physical display selection, and one-click **`⇄ 互换对应` (Swap Mapping)** in the main panel.
- **Dual-Channel Bluetooth + Wi-Fi Failover (Mac + Windows Multi-Host Coexistence)**: Both macOS and Windows editions pre-bundle `adb` and the multi-host companion monitor APK—zero CLI dependencies required. One-click pairing preserves existing tokens across computers (up to 4 hosts connected over BLE simultaneously without kicking each other offline) and automatically prefers the lower-latency channel.
- **Minimal Menu Bar / System Tray & 0ms Instant Open**: Monochrome icon blends natively into macOS and Windows; **left-click** opens the Liquid Glass control panel instantaneously, while **right-click** toggles optional sections (**画面与控光** / **屏幕开关** / **显示拓扑**) on the fly to keep single-monitor setups ultra-clean.
- **One-Click Rebuild Display Topology & Headless Protection (macOS)**: Fixes the common Apple Silicon dual-4K high-refresh issue (`HDMI + DP` or `DP + DP`) where one external monitor fails to get a signal after boot, wake, or hotplug—click **重建显示拓扑** (Rebuild Display Topology) in the panel to re-handshake in software without physically replugging cables. Built-in **Headless Protection** also automatically re-enables the MacBook built-in screen if you unplug all external displays while it is soft-disabled.

## 🖥️ Supported Devices & Platforms

| Monitor Model | Status |
|---|---|
| **Redmi Display G Pro 27U** (2025 · 160Hz) | ✅ Verified |
| **Redmi Display G Pro 27U** (2026 · 144Hz) | ✅ Verified |

- **macOS**: `macOS 13.0+` (Apple Silicon & Intel Universal)
- **Windows**: `Windows 10 1809+ / Windows 11` (x64)

## ⚠️ Before You Begin

> [!IMPORTANT]
> **Local Network Requirement**: Keep **your monitor and Mac (or PC) on the same local network** (connected to the same router or Wi-Fi network, with Guest Network and AP Isolation disabled) so LAN discovery, Wireless ADB, and one-click Bluetooth service deployment work properly.

### Required macOS Permissions

On first launch, the onboarding wizard guides you through granting all three permissions below. If you miss a prompt, you can enable them anytime under **System Settings → Privacy & Security**:

| Permission | Purpose |
|---|---|
| **Local Network** | Discover and connect to monitors on the same LAN (for Wireless ADB control and one-click Bluetooth service setup). |
| **Bluetooth** | Communicate with and control the monitor over Bluetooth Low Energy (BLE). |
| **Accessibility** | Capture native keyboard brightness/volume keys and detect which screen your cursor is on to control the right monitor. |

> [!NOTE]
> **Wireless Control Latency Notice**: Because MiDisplay controls your monitor wirelessly over **Wi-Fi (LAN ADB) or Bluetooth (BLE)** rather than a direct video cable connection, **some wireless communication and hardware response latency is inherent** when adjusting brightness/volume or switching inputs and modes. This is normal behavior—please be aware of and comfortable with this before use.

## 🚀 Quick Start

### 1. Enable Developer Mode & ADB Debugging on the Monitor

1. Using the monitor remote, go to **Settings → About** (设置 → 关于), highlight **Product Model** (产品型号), and press OK **5–7 times** until "You are now a developer" (您已处于开发者模式) appears.
2. Return to **Settings → Account & Security** (设置 → 账号与安全) and set **ADB debugging** (ADB 调试) to **Allow** (允许).
3. Make sure your monitor and computer are on the **same local network** (same router/Wi-Fi, without AP Isolation).

### 2. Download & Install

1. Download the latest `MiDisplay-*-macOS.pkg` from [Releases](https://github.com/mokeryes/MiDisplay/releases) and double-click to install or upgrade in place (**no need to uninstall the previous version**—the installer gracefully quits any running instance, replaces the app, and relaunches automatically; a portable `MiDisplay-*-macOS.zip` is also provided with pre-bundled `adb` and companion APK). Future updates can also be applied with one click under **Settings → General & Shortcuts → Software Update**.
2. If macOS blocks the first launch with an "unverified developer" or "damaged" warning, go to **System Settings → Privacy & Security** and click **Open Anyway** at the bottom, or run `xattr -cr /Applications/MiDisplay.app` in Terminal to clear the quarantine attribute.

<details>
<summary>Windows installation steps (zero external dependencies)</summary>

1. Download and run `MiDisplay-*-Windows-x64-Setup.exe` from [Releases](https://github.com/mokeryes/MiDisplay/releases) (per-user install, no UAC admin prompt, supports seamless in-place upgrade; a portable `MiDisplay-*-Windows-x64.zip` is also available). Both packages **pre-bundle Windows App SDK, VC++ Runtime, official `adb.exe`, and `MiDisplayBLE.apk`** out of the box.
2. Open Display Settings—MiDisplay automatically scans your LAN for monitor IPs (even while TUN proxies such as `sing-box` / Clash are active, verifying real monitors via Android ADB protocol handshakes). Drag or click an IP pill to bind it to a screen, choose **Always allow** (始终允许) on the monitor, and click **One-Click Setup via ADB (Recommended)** to pair Bluetooth. Future releases can be upgraded with one click under **Settings → General & Shortcuts → Software Update**. See [Windows Documentation](windows/README.md) for details.

</details>

### 3. Grant Permissions & Configure Your Display

1. On first launch, `MiDisplay` opens the **System Permissions** (系统权限) guide. Grant all three permissions—**Local Network**, **Bluetooth**, and **Accessibility**—then click **Enter Display Settings** (进入显示器设置).
2. In **Display Settings** (显示器设置), select your external monitor from the left screen list (the app automatically lists all connected screens and associates discovered monitor IPs; if multi-monitor IPs are swapped, simply **drag the IP pills between screens with your mouse** to adjust the mapping; display names default to the system-detected name and can be customized anytime).
3. Enable and verify **Wireless ADB** (无线 ADB) first—when the debugging authorization dialog appears on the monitor, select **Always allow** (始终允许) with the remote.
4. Next, toggle the **Bluetooth (BLE)** (蓝牙（BLE）) switch below and select **One-Click Setup via ADB (Recommended)** (通过 ADB 一键配置（推荐）) from the popup menu to automatically deploy the Bluetooth service and pair. Once paired, Bluetooth stays active independently even if you turn off Wireless ADB or disconnect the monitor from Wi-Fi.

<p align="center">
  <img src="docs/images/macos-settings.png" alt="MiDisplay Display Settings" width="720">
</p>

<details>
<summary>Want an AI coding agent to handle steps 2 &amp; 3 for you?</summary>

After finishing step 1, send this prompt to Claude Code, Codex, or another coding agent:

```text
Follow https://github.com/mokeryes/MiDisplay/blob/main/docs/AGENT-SETUP.md
to install and set up MiDisplay for me. My monitor's IP is <MONITOR IP>.
```

</details>

## 📖 Everyday Use

| Action | How |
|---|---|
| **Open panel / toggle modules** | Left-click the MiDisplay icon in the macOS menu bar (or Windows system tray) to open the panel; right-click on macOS to show or hide optional modules (**画面与控光** / **屏幕开关** / **显示拓扑**) |
| **Switch input & multi-monitor sync** | Click `DP` / `HDMI 1` / `HDMI 2` (badged with connected macOS / Windows host icons); toggle **多屏同步** (Multi-Screen Sync) in the top-right to switch all monitors together |
| **Dual-host split-screen protection** | **异机分屏自动软断开拓扑** is enabled by default under Settings → **通用与快捷键**: monitors switched to another computer auto soft-disconnect while at least one local screen remains visible, and auto-reconnect immediately when switched back |
| **Adjust backlight & speaker volume** | Drag sliders or press keyboard brightness/volume keys (debounced single-shot direct write on release/pause for flicker-free dimming); click the speaker icon to mute. Normally brightness down stops at `1%`—release and hold again for 3 seconds to turn the backlight completely off (`0%`, without disconnecting display topology), then tap any brightness key to restore to `10%`. Hides the monitor's full-screen volume OSD by default (configurable in Settings) |
| **Picture mode & MiniLED local dimming** | Expand **画面与控光** (Picture & Dimming) to switch Standard / Game / Movie and Off / Low / Medium / High dimming |
| **Keyboard capture & global hotkeys** | Native key capture is enabled by default; customize it, record global input-switch hotkeys, or enable launch at login in Settings → **通用与快捷键** |
| **Dual-monitor mapping is swapped** | Click **`⇄ 互换对应`** (Swap Mapping) in the top-right of **屏幕开关** in the main panel, or use **识别屏幕** (Identify Screens) under Settings → **显示器** |
| **Turn individual screens off or on** | Use **屏幕开关** (Screen Power) at the bottom of the panel (macOS); when the MacBook built-in screen is soft-disabled, unplugging all external displays automatically re-enables it |
| **One of two external 4K monitors has no signal (macOS)** | If the dark monitor entered standby, wake it with the remote first (home or settings screen is fine), then click **重建显示拓扑** (Rebuild Display Topology) at the bottom of the **屏幕开关** card to restore both displays without replugging cables |

## ❓ FAQ & Technical Documentation

- **macOS says the developer cannot be verified (or the app is "damaged") on first launch?**
  As an open-source personal project, the app is not Apple-notarized. Go to **System Settings → Privacy & Security** and click **Open Anyway** once, or run `xattr -cr /Applications/MiDisplay.app` in Terminal to remove the download quarantine attribute.
- **Monitor IP is not discovered or connection times out?**
  Verify that **ADB debugging** is enabled on the monitor and both devices are on the same LAN (not a Guest Network or AP-isolated Wi-Fi). You can also enter the monitor's IP manually from its network settings.
- **Keyboard brightness or volume keys don't work?**
  Check that `MiDisplay` is enabled under **System Settings → Privacy & Security → Accessibility** (renamed **设备控制和数据访问** in macOS 27 Simplified Chinese). If you upgraded from an older ad-hoc build to a stably signed release, remove and re-add `MiDisplay` once; subsequent updates signed with the same identity preserve permissions automatically.
- **In a dual-monitor setup, hovering on the left screen controls the right monitor?**
  Click **`⇄ 互换对应`** (Swap Mapping) at the top-right of the **屏幕开关** section in the main panel to swap them immediately.
- **On an Apple Silicon Mac with dual 4K monitors (`HDMI + DP` or `DP + DP`), one screen gets no signal?**
  If the dark monitor entered standby, wake it with the remote first, then click **重建显示拓扑** (Rebuild Display Topology) at the bottom of the **屏幕开关** card in the main panel to re-handshake in software—no cable replugging needed.

For deeper topics (USB installation without ADB, full troubleshooting, protocol architecture, and building from source):
- 📘 **[Technical Documentation & Troubleshooting (docs/TECHNICAL.md)](docs/TECHNICAL.md)** (Chinese)
- 🪟 **[Windows Guide (windows/README.md)](windows/README.md)** (Chinese)

<a id="acknowledgments"></a>

## 🙏 Acknowledgments & Technical References

> The underlying hardware protocols, register-write pipelines, and cross-platform dual-transport architecture were pioneered by upstream open-source authors; **MiDisplay** builds upon their foundational work with UI/UX refinement, multi-monitor & rotation ergonomics, turnkey packaging, and visual polish. In the spirit of academic citation, we formally acknowledge the following foundational projects and their core technical contributions:

- **`[1]` HanHan666666. *MonitorSwitch: Redmi G Pro 27U Control Utility (`redmi-g-pro-27u-monitorswitch`)*. GitHub Repository, MIT License.**
  <https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch>
  - **Citation & Lineage**: MiDisplay is forked directly from this repository, inheriting its cross-platform architecture (macOS SwiftUI menu bar app + Windows C++/WinRT & WinUI 3 tray app + pure-Java Android sideloaded companion service) and original engineering breakthroughs:
    - **Offline BLE Control Protocol & Companion Service (`com.monitorswitch.ble`)**: Designed the custom GATT service (`7E3A0001-9B4C-4F12-A8D5-6C1E2B3A4D00`) that operates without system Bluetooth pairing dialogs, application-layer `AUTH <token>` authentication, GATT Notify state synchronization, and one-click ADB provisioning pipeline;
    - **`VolDirectTool` System-Level Direct Volume Control**: Overcame firmware `media_session` false-success writes and shell `AppOps` package-ownership checks by launching `app_process` through `TvService` and invoking `AudioManager.setStreamVolume` directly from a `system` context obtained via `ActivityThread.systemMain()`;
    - **Dual-Channel BLE + Wireless ADB Latency-Based Routing & Failover**, together with native keyboard media-key interception and key-repeat acceleration state machines.

- **`[2]` YiHoooong. *Mimonitor_Toolbox: Redmi G Pro 27U Monitor Toolbox*. GitHub Repository, MIT License.**
  <https://github.com/YiHoooong/Mimonitor_Toolbox>
  - **Citation & Underlying Hardware Provenance** (also cited as the hardware reverse-engineering foundation of `[1]`):
    - **MTK Hardware Register Direct-Write Tool (`MtkDirectTool.jar`) & Backlight/Dimming Pipeline**: Solved the firmware limitation where writing Android `settings` alone does not change physical backlight, establishing the three-step pipeline ("MTK register direct write (`g_disp__disp_back_light` / `g_video__vid_local_dimming`) → `PIC_MODE_CHANGED` display-pipeline refresh broadcast → `settings` persistence") along with SDR / HDR independent picture-mode slot mappings;
    - **Xiaomi TV `TvService` (`mitv.internal.ITvService`) Privileged Command Convention & Input-Switching Protocol**: Uncovered privileged command execution on non-rooted firmware via `service call TvService 3` with `${IFS}` whitespace encoding, as well as the `EXTSRC_PLAY` external input Intent and physical port ID mapping (`HDMI1=23, HDMI2=24, DP=29, USB-C=30`);
    - **`AdbGuardian` Monitor-Side Keep-Alive & STR Wakeup Practices**: Contributed stub `AccessibilityService` process elevation, `mitv.action.STR_BOOT_COMPLETED` suspend-to-RAM wakeup broadcast handling, the `persist.appcontrol_w_mask` standby whitelist mask, and `AlarmManager` fallback wakeup.

- **`[3]` Google LLC. *Android SDK Platform-Tools (`adb`)*. Apache License 2.0.**
  <https://developer.android.com/tools/releases/platform-tools>
  - **Citation**: The macOS release bundles Google's official universal `adb` binary for LAN device discovery, one-click initial BLE service deployment, and the Wi-Fi failover transport.

## 📄 License

Released under the [MIT License](LICENSE), retaining all original copyright and license notices for upstream project `[1]` and bundled components `[2]` (MIT License) and `[3]` (Apache License 2.0).
