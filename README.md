<div align="center">
  <img src="Assets/Logo.png" alt="MiDisplay Logo" width="96" height="96">
  <h1>MiDisplay</h1>
  <p>
    <strong>多屏如一。</strong><br>
    跨越单机与多机，重新定义屏幕排列、键鼠协作与文件传输。<br>
    原生支持 macOS 与 Windows。
  </p>

  <p>
    <a href="https://github.com/mokeryes/MiDisplay/releases"><img src="https://img.shields.io/github/v/release/mokeryes/MiDisplay?style=flat-square&color=10B981&labelColor=111113" alt="Latest Release"></a>
    <a href="https://github.com/mokeryes/MiDisplay/releases"><img src="https://img.shields.io/badge/macOS-13%2B%20Universal-242428?style=flat-square&labelColor=111113" alt="macOS 13+ Universal"></a>
    <a href="https://github.com/mokeryes/MiDisplay/releases"><img src="https://img.shields.io/badge/Windows-10%2F11%20x64-242428?style=flat-square&labelColor=111113" alt="Windows 10/11 x64"></a>
    <a href="LICENSE"><img src="https://img.shields.io/badge/License-MITNC--1.0-242428?style=flat-square&labelColor=111113" alt="License: MITNC-1.0"></a>
  </p>

  <p>
    <strong>简体中文</strong> | <a href="README.en.md">English</a>
  </p>
</div>

https://github.com/user-attachments/assets/5db0cec9-522e-463a-8e85-4aed2f39e9a8

---

### 屏幕校准

**所见，即对齐。**

告别系统设置里的缩略图盲猜。开启全屏光学标尺与激光参考线，直接在真实屏边拖动对齐——无论是一台电脑的多块屏幕（含 iPad 随航），还是跨越 Mac 与 Windows 的多设备桌面。无需授予 macOS 系统权限，重启或解绑后排列永久保留。

<p align="center">
  <img src="docs/images/macos-synergy-layout.png" alt="MiDisplay 屏幕排列与双机协同" width="720">
</p>

---

### 键鼠共用

**一套键鼠，游走所有屏幕。**

按住快捷键（macOS `⌃+⌘` / Windows `Ctrl+Alt`），沿刚刚校准好的物理边缘自然滑入另一台电脑。支持 `Mac ↔ Windows`、`Mac ↔ Mac` 与 `Windows ↔ Windows`：跨系统自动适配快捷键习惯，同系统原生直通，本机点按与拖拽零误触。

---

### 剪贴板共用

**这里复制，那里粘贴。**

文字、截图、文件与文件夹，在一台电脑复制，切到另一台电脑直接粘贴。无需经过云端，局域网内即时直达。

---

### 文件拖拽

**拖过去，松手就好。**

拖住文件或整个文件夹，按住快捷键滑过屏幕边缘，直接放进另一台电脑的任意文件夹或聊天窗口。支持多任务同时传输与逐项暂停、继续、取消，遇到同名文件自动编号，绝不覆盖原文件。

---

### 外接显示器控制

**亮度、音量与信号源，抬手即调。**

原生支持任意外接显示器，键盘媒体键自动跟随鼠标所在屏幕；双电脑共用屏幕时自动避让已切走的显示器，杜绝鼠标跑丢。同时完整支持 **Redmi 显示器 G Pro 27U** 蓝牙断网直连、画面模式与 MiniLED 控光。

<p align="center">
  <img src="docs/images/macos-panel.png" alt="MiDisplay macOS 控制面板" height="420">
  &nbsp;&nbsp;&nbsp;
  <img src="docs/images/windows-panel.png" alt="MiDisplay Windows 控制面板" height="420">
</p>

---

## 开始使用

- **macOS（13.0+，Apple Silicon & Intel）**：前往 [Releases](https://github.com/mokeryes/MiDisplay/releases) 下载 `MiDisplay-*-macOS.pkg` 双击安装或直接覆盖升级（亦提供 `.zip`）。打开即用，零权限弹窗拦截；仅在启用键盘接管、局域网协同或蓝牙控屏时按需授权。
- **Windows（10 / 11 x64）**：前往 [Releases](https://github.com/mokeryes/MiDisplay/releases) 下载 `MiDisplay-*-Windows-x64-Setup.exe` 双击安装（无需管理员权限，亦提供便携 `.zip`）。详见 [Windows 说明](windows/README.md)。

<details>
<summary>Redmi 显示器 G Pro 27U 无线配置指南（可选）</summary>

1. 用遥控器进入显示器 **设置 → 关于**，连按 **产品型号** 5～7 次开启开发者模式，再在 **设置 → 账号与安全** 打开 **ADB 调试**。
2. 在 MiDisplay **设置 → 显示器** 选中外接屏并点击 **扫描 IP** 绑定显示器。
3. 开启 **无线 ADB** 并在显示器弹窗选 **始终允许**，再开启 **蓝牙（BLE）→ 通过 ADB 一键配置（推荐）**。配对后断开 Wi-Fi 仍可用蓝牙控制。

<p align="center">
  <img src="docs/images/windows-settings.png" alt="MiDisplay 显示器设置" width="660">
</p>

也可交给 AI 编程助手代为配置：

```text
请按照 https://github.com/mokeryes/MiDisplay/blob/main/docs/AGENT-SETUP.md
帮我安装并配置 MiDisplay。我的显示器 IP 是 <显示器 IP>。
```

</details>

---

## 常见问题

- **macOS 首次打开提示「无法验证开发者」？**
  前往 **系统设置 → 隐私与安全性** 底部点一次 **仍要打开**，或在终端执行 `xattr -cr /Applications/MiDisplay.app`。
- **键盘媒体键或键鼠共用没反应？**
  macOS 请确认已在 **辅助功能**（macOS 27 中文为「设备控制和数据访问」）中勾选 `MiDisplay`；Windows 若需控制管理员权限窗口，请在设置中开启「以管理员权限自启」。
- **局域网找不到另一台电脑？**
  请确认两台设备在同一局域网且未开启路由器 AP 隔离；Windows 端请允许 MiDisplay 通过专用网络防火墙。

进阶文档：[Windows 说明](windows/README.md) · [技术文档、故障排查与源码构建](docs/TECHNICAL.md)

---

<a id="acknowledgments"></a>

## 鸣谢与许可

基于以下开源项目演进而来（详细技术溯源见 [技术文档](docs/TECHNICAL.md#技术溯源与参考文献)）：

- [MonitorSwitch](https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch)（HanHan666666 · MIT）：初始派生上游，奠定双端基础框架、显示器端蓝牙服务与音量直写方案。
- [Mimonitor_Toolbox](https://github.com/YiHoooong/Mimonitor_Toolbox)（YiHoooong · MIT）：提供 Redmi G Pro 27U 背光、控光、切源与待机保活控制基础。
- [Android SDK Platform-Tools (`adb`)](https://developer.android.com/tools/releases/platform-tools)（Google LLC · Apache-2.0）：内置用于智能显示器发现与首次蓝牙服务部署。

本项目采用 [MITNC-1.0 (MIT + NO CLAUDE License)](LICENSE) 协议发布（源码可用协议 / Source-Available，`LicenseRef-MITNC-1.0`）；上游与随包第三方组件的原有许可声明详见 [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md)。
