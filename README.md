<div align="center">
  <img src="Assets/Logo.png" alt="MiDisplay Logo" width="104" height="104">
  <h1>MiDisplay</h1>
  <p>
    <strong>用全新的方式校准你的多屏桌面——直接在真实屏幕边缘对齐排列，无论它们连在同一台电脑，还是跨越多台不同设备。</strong><br>
    同时集齐跨设备键鼠穿越、并行拖拽传文件与任意外接显示器控制，原生支持 macOS 与 Windows。
  </p>

  <p>
    <a href="https://github.com/mokeryes/MiDisplay/releases"><img src="https://img.shields.io/github/v/release/mokeryes/MiDisplay?style=flat-square&color=10B981&labelColor=111113" alt="Latest Release"></a>
    <a href="https://github.com/mokeryes/MiDisplay/releases"><img src="https://img.shields.io/badge/macOS-13%2B%20Universal-242428?style=flat-square&labelColor=111113" alt="macOS 13+ Universal"></a>
    <a href="https://github.com/mokeryes/MiDisplay/releases"><img src="https://img.shields.io/badge/Windows-10%2F11%20x64-242428?style=flat-square&labelColor=111113" alt="Windows 10/11 x64"></a>
    <a href="LICENSE"><img src="https://img.shields.io/github/license/mokeryes/MiDisplay?style=flat-square&color=242428&labelColor=111113" alt="License"></a>
  </p>

  <p>
    <strong>简体中文</strong> | <a href="README.en.md">English</a>
  </p>

  <p>
    <sub>基于 <a href="https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch">MonitorSwitch</a> 与 <a href="https://github.com/YiHoooong/Mimonitor_Toolbox">Mimonitor_Toolbox</a> 演进而来 · <a href="#acknowledgments">鸣谢</a></sub>
  </p>
</div>

https://github.com/user-attachments/assets/5db0cec9-522e-463a-8e85-4aed2f39e9a8

<p align="center">
  <sub>实拍演示（1080p）：Windows 11 竖屏 + macOS 4K 横屏 + iPad 随航 + MacBook Pro 四屏实时光学激光对齐——所见即所得，告别拖小方块盲猜</sub>
</p>

---

## 为什么选择 MiDisplay？

### 1. 全新的屏幕排列校准——单机、跨机同一套直觉

用过双屏或三屏的人都遇到过同一个烦恼：在系统设置里对着缩略图小方块拖动屏幕高度，应用后移动鼠标跨过边框，发现指针要么往上跳一截、要么卡在死角，只能切回设置反复盲调；如果桌面上同时放着 Mac 和 Windows，更是无从对齐。

MiDisplay 换了一种彻底直观的方式：

- **直接在真实屏幕上对齐**：点一下「校准屏幕」，所有屏幕边缘立即浮现光学标尺与接缝手柄，光标化作横跨全部屏幕的激光参考线——直接盯着真实边框拖动，眼睛看到齐了，松手立刻生效。
- **单台电脑开箱即用**：笔记本 + 外接屏、多块不同尺寸横竖屏、甚至 **Mac + iPad 随航** 都能一起校准；macOS 端**不需要授予任何系统权限**，重启电脑、休眠唤醒或断开多机配对后，本机排列依然原封不动保留。
- **多台电脑无缝延续**：桌面上同时有 Mac 与 Windows（或双 Mac / 双 Windows）时，用完全一样的交互把跨设备屏幕也对齐到毫米级，对齐后的接缝直接成为跨屏键鼠和拖文件的精准通道。

<p align="center">
  <img src="docs/images/macos-synergy-layout.png" alt="MiDisplay 融合式多屏排列与双机协同设置界面" width="740">
</p>
<p align="center">
  <sub>融合式屏幕排列画布：同一视图直观呈现桌面上所有本机与对端屏幕、跨机边界与连接状态</sub>
</p>

---

### 2. 校准之后，多台电脑像一台一样顺手

把桌面上的屏幕对齐之后，跨设备协作自然水到渠成（支持 `Mac ↔ Windows`、`Mac ↔ Mac`、`Windows ↔ Windows` 局域网直连）：

- **丝滑跨屏键鼠**：按住触发键（macOS `⌃+⌘` / Windows `Ctrl+Alt`）沿刚校准好的真实边框滑过去，直接控制另一台电脑；跨系统自动适配常用快捷键习惯，同系统保持原生键位直通，在本机内点按或拖文件零误触。
- **拖拽 & 复制并行传文件**：拖着文件或文件夹按住触发键滑进另一台电脑的窗口松手，直接无损复制到目标目录（同样支持常规复制粘贴）；大文件传输时可随时并发传其他小文件，悬浮进度胶囊支持逐项 **暂停 / 继续 / 取消**，遇到同名文件自动编号绝不覆盖。

---

### 3. 顺手的外接显示器控制（原生双端，开箱即用）

<p align="center">
  <img src="docs/images/macos-panel.png" alt="MiDisplay macOS 控制面板" height="440">
  &nbsp;&nbsp;&nbsp;
  <img src="docs/images/windows-panel.png" alt="MiDisplay Windows 控制面板" height="440">
</p>
<p align="center">
  <sub>左：macOS 浅色控制面板　｜　右：Windows 深色控制面板（原生界面，均自动跟随系统深浅外观）</sub>
</p>

- **任意外接显示器开箱即控**：免折腾直接调节亮度、音量与切换信号源；按键盘亮度/音量键自动跟随当前鼠标所在的屏幕生效；支持多屏同步切源、自定义快捷键与单屏软开关（拔掉全部外接屏时自动点亮笔记本内屏防黑屏，macOS 另提供「重建显示拓扑」免插拔恢复双 4K 信号）。
- **异机分屏自动防鼠标跑丢**：两台电脑共用多块显示器时，切给另一台电脑的屏幕会自动从本机桌面暂时收起，防止鼠标滑进看不见的“幽灵屏”或窗口隐身，切回本机后瞬间恢复原排列。
- **Redmi 显示器 G Pro 27U 无线深度增强**：开箱内置全部组件，支持蓝牙断网直连（最多 4 台主机共存不互踢）+ Wi-Fi 双通道、标准/游戏/电影画面模式、MiniLED 四档控光、默认隐藏显示器自带音量条、长按 3 秒纯黑熄屏与接口主机桌面剪影标识。

---

## 快速上手

### 1. 下载安装（支持免卸载直接覆盖升级）

- **macOS（13.0+，Apple Silicon & Intel 通用）**：前往 [Releases 页面](https://github.com/mokeryes/MiDisplay/releases) 下载 `MiDisplay-*-macOS.pkg` 双击安装或直接覆盖升级（无需先卸载，也提供便携包 `.zip`）。后续可在软件 **「设置 → 通用与快捷键 → 软件更新」** 中一键原地升级，升级后系统权限自动保留。
- **Windows（10 / 11 x64）**：前往 [Releases 页面](https://github.com/mokeryes/MiDisplay/releases) 下载 `MiDisplay-*-Windows-x64-Setup.exe` 双击安装（无需管理员权限，支持覆盖升级；亦提供免安装便携 `.zip`，零外部依赖）。更多细节见 [Windows 专项说明](windows/README.md)。

### 2. 零弹窗，按需授权

首次打开 MiDisplay **不弹出任何系统权限阻塞框**——装好就能直接控制外接屏并体验单机多屏光学屏幕校准。仅当你主动开启以下高级功能时，软件才会按需引导授权：

| 功能 | 需要的权限（仅 macOS） |
|---|---|
| 键盘亮度 / 音量键接管、全局热键、跨屏键鼠 | **辅助功能**（macOS 27 中文为「设备控制和数据访问」） |
| 发现局域网协同电脑 / 无线智能显示器 | **本地网络** |
| Redmi 显示器 G Pro 27U 蓝牙断网直连 | **蓝牙** |

### 3. 三步用起来

- **单机校准多屏**：点菜单栏 / 托盘图标打开设置 → 点击 **「校准屏幕」** → 拖动相邻屏幕边缘对齐激光参考线 → 按 `ESC` 或点击顶部 **「完成」**。
- **多机协同与传文件**：两台电脑接入同一局域网（未开启访客隔离）→ 在 **「双机协同」** 页一键配对 → 校准一次屏幕边缘 → 按住触发键（macOS `⌃+⌘` / Windows `Ctrl+Alt`）即可跨屏控制键鼠或直接拖文件。
- **日常控屏**：左键点击菜单栏 / 托盘图标秒开面板，右键可按需精简隐藏不用的模块。

<details>
<summary>可选：Redmi 显示器 G Pro 27U 无线蓝牙 / Wi-Fi 深度控制配置</summary>

1. 用显示器遥控器进入 **设置 → 关于**，选中 **产品型号** 连按确认键 **5～7 次**开启开发者模式；返回 **设置 → 账号与安全** 打开 **ADB 调试**（确保显示器与电脑在同一局域网）。
2. 在 MiDisplay **「设置 → 显示器」** 选中外接屏，点击 **「扫描 IP」** 绑定显示器（多屏可拖动 IP 胶囊调整对应关系）。
3. 开启 **「无线 ADB」** 并在显示器弹窗选 **「始终允许」**，随后打开 **「蓝牙（BLE）」→「通过 ADB 一键配置（推荐）」** 即可完成部署。配对后即使关闭显示器 Wi-Fi，蓝牙仍可独立稳定使用。

<p align="center">
  <img src="docs/images/windows-settings.png" alt="MiDisplay 显示器与无线配置设置页" width="680">
</p>

也可以直接把下面指令交给 AI 编程助手代为配置：

```text
请按照 https://github.com/mokeryes/MiDisplay/blob/main/docs/AGENT-SETUP.md
帮我安装并配置 MiDisplay。我的显示器 IP 是 <显示器 IP>。
```

</details>

---

## 常见问题

- **macOS 首次打开提示「无法验证开发者」或「已损坏」？**
  个人开源项目未接入付费 Apple 公证，前往 **系统设置 → 隐私与安全性** 底部点一次 **「仍要打开」**，或在终端执行 `xattr -cr /Applications/MiDisplay.app` 即可。
- **休眠唤醒、重启或解绑双机后，校准好的多屏排列会丢吗？**
  不会。本机多屏排列独立保存，休眠唤醒与解绑双机都不会抹掉已校准的屏幕位置。
- **键盘媒体键或跨屏键鼠没反应？**
  macOS 请确认已在 **辅助功能**（macOS 27 为「设备控制和数据访问」）中勾选 `MiDisplay`；Windows 若需要跨屏操作管理员权限窗口（如任务管理器），可在设置中开启「以管理员权限自启」。
- **局域网搜不到另一台电脑？**
  请确认两台电脑在同一局域网且路由器未开启 AP 隔离 / 访客网络；Windows 如启用防火墙，请允许 MiDisplay 专用网络访问。

想了解底层实现原理、完整故障排查、U 盘安装或从源码自行构建，请参阅：
- [Windows 专项说明（windows/README.md）](windows/README.md)
- [技术文档、故障排查与源码构建（docs/TECHNICAL.md）](docs/TECHNICAL.md)

---

<a id="acknowledgments"></a>

## 鸣谢与开源许可

MiDisplay 早期基于以下优秀的开源项目演进而来，特此向原作者致谢（完整的底层协议与硬件寄存器级技术溯源请参阅 [技术文档 · 技术溯源与参考文献](docs/TECHNICAL.md#技术溯源与参考文献)）：

- **[MonitorSwitch](https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch)**（HanHan666666，MIT License）：本项目最初派生自该仓库，继承了其跨平台双端基础框架、显示器端蓝牙断网伴侣服务与系统级音量直写方案。
- **[Mimonitor_Toolbox](https://github.com/YiHoooong/Mimonitor_Toolbox)**（YiHoooong，MIT License）：攻克了 Redmi 显示器 G Pro 27U 的底层背光/控光直写、输入源切换与待机保活等关键硬件控制基础。
- **[Android SDK Platform-Tools (`adb`)](https://developer.android.com/tools/releases/platform-tools)**（Google LLC，Apache License 2.0）：随发布包内置，用于智能显示器发现与首次蓝牙服务一键部署。

本项目以 [MIT License](LICENSE) 开源发布，并完整保留上述上游项目与内置组件的原始版权及许可声明。
