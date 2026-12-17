<div align="center">
  <img src="Assets/Logo.png" alt="MiDisplay Logo" width="120" height="120">
  <h1>MiDisplay</h1>
  <p>
    开源跨平台多显示器控制与多机协同中心（macOS &amp; Windows）——<br>
    统一掌控任意外接显示器（DDC/CI 亮度、音量与信号源）、单机 / 多机毫米级光学屏幕校准、免硬件跨设备键鼠穿越与无限大文件并行拖拽传输，<br>
    同时完整保留对 <strong>Redmi 显示器 G Pro 27U</strong> 的蓝牙（BLE）+ 无线 ADB 深度硬件控制增强。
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

  <br>

  <p align="center">
    <img src="docs/images/macos-panel.png" alt="MiDisplay 控制面板" width="340" valign="top">
    &nbsp;&nbsp;
    <img src="docs/images/macos-context-menu.png" alt="MiDisplay 右键模块开关" width="236" valign="top">
  </p>

  <p>
    <sub>基于 <a href="https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch">MonitorSwitch</a> 与 <a href="https://github.com/YiHoooong/Mimonitor_Toolbox">Mimonitor_Toolbox</a> 的底层开源成果演进而来 · <a href="#acknowledgments">鸣谢与技术引用</a></sub>
  </p>
</div>

---

## 核心能力全景

MiDisplay 面向三大高频桌面场景设计，采用 Smoked Obsidian 单色极简 Liquid Glass 视觉语言，零第三方品牌商标依赖，开箱即用：

### 1. 通用外接显示器控制（非智能屏开箱支持 + 智能屏深度增强）

- **标准 DDC/CI 硬件控制**：原生支持任意兼容 DDC/CI 的外接显示器亮度调节、扬声器音量控制与视频输入源切换（macOS 原生 IOKit / DDC 与 Windows `dxva2` Monitor Configuration API），无智能显示器也可直接使用。
- **键盘原生亮度 / 音量键同步**：直接按键盘亮度键与音量键控制当前光标所在屏幕，防抖直写无闪烁；支持多屏同步切源、自定义全局快捷键与单屏软开关（macOS 内置**拔掉全部外接屏自动恢复内屏**防全黑保护，以及一键「重建显示拓扑」免插拔恢复双 4K 信号）。
- **Redmi 显示器 G Pro 27U 无线深度增强**：开箱内置通用 `adb` 与多主机版 `MiDisplayBLE.apk`，支持蓝牙（BLE 断网直连，最多 4 台主机共存不互踢）+ 无线 ADB 双通道低延迟择优、画面模式（标准 / 游戏 / 电影）、MiniLED 四档控光、默认隐藏全屏音量条 UI、长按 3 秒 `0%` 纯黑熄屏与接口主机标识（纯单色 `mac` / `win` 等宽字标）。
- **异机分屏防鼠标越界**：双电脑共享多屏时，切给另一台电脑的显示器可自动临时软断开本机显示拓扑，彻底消除鼠标滑入不可见「幽灵屏」与窗口隐身；切回本机端口时即时重连并恢复原横竖屏排布。

### 2. 单电脑多显示器 —— 免权限光学屏幕校准（物理毫米级对齐）

- **macOS 零系统权限即可单机校准**：无需授予辅助功能、蓝牙或本地网络权限，安装启动后即可在设置中直接点击「校准屏幕」进入全屏实景光学标尺模式，支持沿相邻屏幕交界接缝精细拖拽校准虚拟位置、平行激光对齐参考线辅助、按一次 `ESC` 拦截退出或点击顶部轻浮层「完成」确认，且完整纳管 **iPad Sidecar** 拓展屏。
- **独立工作区永久持久化**：本机多屏物理毫米偏移独立持久化至本地工作区（macOS `display_workspace.json` / Windows 注册表独立配置），**未配对重启或双机解绑后 100% 完整保留本机校准布局**；内置休眠 12s / 唤醒 8s 拓扑冻结窗口，杜绝系统睡眠唤醒瞬间残缺拓扑冲毁多屏排列。

### 3. 多电脑多显示器协同（`Mac ↔ Windows` / `Mac ↔ Mac` / `Windows ↔ Windows`）

- **Soft KVM 无缝跨屏键鼠**：按住跨屏触发键（macOS `⌃+⌘` / Windows `Ctrl+Alt`）即可沿实际校准后的物理接缝自由滑入对端电脑，跨设备边缘呈现与校准一致的光学引导光带；支持异构配对（`Mac ↔ Windows` 自动映射修饰键）与同构配对（`Mac ↔ Mac`、`Windows ↔ Windows` 修饰键原生直通）。
- **源设备无干预与系统级健壮性**：跨屏态激活期间若在源设备内部点击或拖动文件，MiDisplay 自动剥离/中和触发修饰键（不误弹 Finder 右键菜单、不误触发 Windows 浏览器缩放），对源设备本地行为零干预；Windows 端内置 UAC 安全桌面自动逃生收回光标、2.5ms 高精度 `WaitableTimer` 消息循环与单次 UAC 提权自启支持。
- **跨设备双向并行文件传输（拖拽直传 + 剪贴板复制粘贴）**：
  - **跨屏拖拽直传**：源设备拖动文件或文件夹时按住触发键即可跨屏滑入目标设备，松手自动识别目标目录完成无损复制（支持中途放回延迟取消、未识别目录自动回退默认接收目录并通知）。
  - **多任务并行与暂停/继续**：大文件传输期间可随时并行传输其他小文件而不打断大任务；桌面悬浮胶囊与菜单栏实时展示多行进度与速度/ETA，支持逐项 **「暂停 / 继续 / 取消」** 灵活调配带宽。
  - **零覆盖原子落盘**：双端内置子目录与大小写折叠防撞名保护、平台原生无覆盖原子重命名（Windows `MoveFileExW` / macOS `renamex_np`）及脱敏 `[XFER]` 生命周期诊断日志。

---

## 支持平台与设备矩阵

| 能力维度 | 适用设备 / 范围 | 支持状态 |
|---|---|---|
| **运行平台** | `macOS 13.0+`（Apple Silicon & Intel 通用包）<br>`Windows 10 1809+ / Windows 11`（x64） | 已全面支持 |
| **通用外接显示器控制** | 任意支持 DDC/CI 的外接显示器（亮度 / 音量 / 输入源） | 开箱支持 |
| **单机多屏光学屏幕校准** | 单电脑多显示器（含 macOS + iPad Sidecar，支持最多 16 屏拓扑） | 免权限开箱支持 |
| **多机协同（Soft KVM + 文件传输）** | `Mac ↔ Windows`、`Mac ↔ Mac`、`Windows ↔ Windows`（局域网直连） | 已全面支持 |
| **智能显示器深度无线控制** | **Redmi 显示器 G Pro 27U**（2025 款 160Hz / 2026 款 144Hz，BLE + 无线 ADB） | 完整增强支持 |

---

## 零弹窗按需授权（JIT 权限模型）

首次打开 MiDisplay **不弹出任何系统权限阻塞弹窗**，也不在后台自动触发局域网扫描或蓝牙枚举——安装后即可直接体验主面板控制与单机多屏光学屏幕校准。仅当你主动开启以下高级功能时，软件才会按需引导授予对应单项权限：

| macOS 系统权限 | 仅在何时按需请求 | 用途说明 |
|---|---|---|
| **辅助功能**（macOS 27 中文为 **「设备控制和数据访问」**） | 开启「接管键盘亮度/音量键」、录制全局热键或启用「Soft KVM 跨屏键鼠」时 | 捕获媒体键/全局热键，并在多机协同期间转发键鼠事件。 |
| **本地网络（内网）权限** | 在设置中点击「局域网发现/配对电脑」或启用「Redmi 无线 ADB 扫描」时 | 发现同一局域网内的协同主机或智能显示器并建立直连通道。 |
| **蓝牙权限** | 启用 Redmi 显示器 G Pro 27U 的「蓝牙（BLE）断网控制」时 | 通过低功耗蓝牙（BLE）与显示器直连通信。 |

> [!NOTE]
> **关于免重授权稳定签名（macOS）**：正式发布的 macOS 安装包采用锚定团队标识的稳定代码签名（不含 `cdhash`），后续应用内一键更新或 `.pkg` 覆盖升级后系统权限将自动保留，无需反复删除重授。

---

## 快速开始

### 1. 下载并安装

- **macOS**：前往 [Releases 页面](https://github.com/mokeryes/MiDisplay/releases) 下载最新版 `MiDisplay-*-macOS.pkg` 双击安装（自动优雅退出旧版、直接覆盖升级并重启，**无需先卸载**；另提供便携包 `MiDisplay-*-macOS.zip`）。首次打开若提示「无法验证开发者」，前往 **系统设置 → 隐私与安全性** 底部点击 **「仍要打开」**，或在终端执行 `xattr -cr /Applications/MiDisplay.app`。后续可在 **「设置 → 通用与快捷键 → 软件更新」** 中一键原地升级。
- **Windows**：前往 [Releases 页面](https://github.com/mokeryes/MiDisplay/releases) 下载 `MiDisplay-*-Windows-x64-Setup.exe` 双击安装（当前用户安装无需管理员权限，支持覆盖升级；另提供免安装便携版 `MiDisplay-*-Windows-x64.zip`，均已内置 Windows App SDK、VC++ 运行库、官方 `adb.exe` 与 `MiDisplayBLE.apk`）。更多细节见 [Windows 专项说明](windows/README.md)。

### 2. 按场景上手

#### 场景 A：通用外接显示器控制 & 单机多屏校准（开箱即用）
1. 左键点击顶部菜单栏（Windows 为右下角系统托盘）的 MiDisplay 图标即可 0ms 打开控制面板，直接调节外接显示器亮度、音量或切换信号源；右键点击图标可按需精简或展开面板模块。
2. 多显示器用户打开 **「设置 → 双机协同与排列」**，点击 **「校准屏幕」** 进入实景光学标尺模式：直接拖动相邻屏幕交界蓝边对齐物理高度，松手即时生效，按 `ESC` 或点击屏幕顶部 **「完成」** 退出并永久保存至本机独立工作区。

#### 场景 B：多机协同（Soft KVM 跨屏键鼠 + 并行文件传输）
1. 确保两台电脑处于同一局域网（支持有线直连或同一路由器/Wi-Fi，未开启 AP 隔离），在任一端打开 **「设置 → 双机协同」** 发起局域网发现并点击配对，对端点击「允许」完成零密码加密信任绑定。
2. 进入 **「校准屏幕」** 调整跨机屏幕接缝位置并点击「完成」。
3. 按住触发键（macOS `⌃+⌘` / Windows `Ctrl+Alt`）滑过跨机边缘即可自由控制对端键鼠；拖动文件/文件夹时按住触发键跨屏松手即可并行复制到目标目录，进度胶囊支持随时单独暂停、继续或取消。

<p align="center">
  <img src="docs/images/macos-settings.png" alt="MiDisplay 设置界面" width="720">
</p>

<details>
<summary>场景 C：Redmi 显示器 G Pro 27U 无线蓝牙 / ADB 深度控制配置（可选）</summary>

> **局域网环境要求**：首次配对请保持显示器与电脑处于同一局域网（未开启访客网络或 AP 隔离）。由于无线控制经由 Wi-Fi ADB 或 BLE 传输，调节亮度/音量或切源时存在轻微硬件响应延迟，属无线通道正常现象。

1. 用显示器遥控器进入 **设置 → 关于**，选中 **产品型号** 连续按确认键 **5～7 次**开启开发者模式；返回 **设置 → 账号与安全** 将 **ADB 调试** 设为 **允许**。
2. 在 MiDisplay **「设置 → 显示器」** 选择对应外接屏，点击扫描发现局域网显示器 IP 并绑定（多屏可直接拖动 IP 胶囊调整对应关系）。
3. 启用 **「无线 ADB」** 并在显示器弹窗中选择 **「始终允许」**，随后开启 **「蓝牙（BLE）」** 并选择 **「通过 ADB 一键配置（推荐）」** 自动部署多主机服务包并完成配对。配对后即使断开显示器 Wi-Fi，蓝牙通道仍可独立稳定使用。

也可以把下方指令发给 AI 编码助手代为配置：

```text
请按照 https://github.com/mokeryes/MiDisplay/blob/main/docs/AGENT-SETUP.md
帮我安装并配置 MiDisplay。我的显示器 IP 是 <显示器 IP>。
```

</details>

---

## 日常高频操作速查

| 常见操作 | 使用方式 |
|---|---|
| **打开面板 / 定制精简模块** | 左键点击菜单栏 / 托盘图标秒开面板；右键点击可按需显隐可选模块 |
| **单机 / 多机物理屏幕校准** | 在设置中点击 **「校准屏幕」** → 拖动相邻屏幕接缝对齐激光基准线 → 按 `ESC` 或点顶部 **「完成」** |
| **跨设备键鼠穿越（Soft KVM）** | 按住触发键（macOS `⌃+⌘` / Windows `Ctrl+Alt`）滑过跨机边缘；按住期间跨屏自由往返，源设备本地拖拽零干预 |
| **跨设备并行文件传输** | 拖住文件 + 按住触发键跨屏松手直传目标目录，或 `⌘C`/`Ctrl+C` + `⌘V`/`Ctrl+V`；悬浮胶囊与菜单栏支持多任务独立暂停/继续/取消 |
| **调节亮度 / 音量与熄屏** | 拖动滑块或按键盘亮度 / 音量键；智能显示器支持亮度减至 `1%` 后再长按 3 秒纯黑熄屏（`0%`），单击任一亮度键恢复至 `10%` |
| **多屏映射纠偏与拓扑救星** | 双屏指针对应反了点 **`⇄ 互换对应`**；macOS 双 4K 外接屏单边无信号时点 **「重建显示拓扑」** 免插拔重握手 |

---

## 常见问题与进阶文档

- **首次打开 macOS 提示「无法验证开发者」或「已损坏」？**
  开源个人项目未接入付费 Apple 公证服务，前往 **系统设置 → 隐私与安全性** 底部点击 **「仍要打开」** 一次，或在终端运行 `xattr -cr /Applications/MiDisplay.app` 即可。
- **键盘媒体键或跨屏键鼠无响应？**
  确认 **系统设置 → 隐私与安全性 → 辅助功能**（macOS 27 中文为 **「设备控制和数据访问」**）已勾选 `MiDisplay`；Windows 端若前台为管理员权限窗口（如任务管理器），可在设置中开启「以管理员权限自启」。
- **单机校准多屏后，解绑双机协同或重启电脑布局会丢吗？**
  不会。本机多屏物理校准布局保存在独立工作区文件中，未配对重启与解绑双机均 100% 保留本机毫米偏移。
- **局域网搜不到对端电脑或智能显示器？**
  请确认两台设备处于同一局域网且未开启路由器 AP 隔离 / 访客网络；Windows 端如开启防火墙，请放行 MiDisplay 专用网络入站规则。

更多深度技术文档（U 盘免 ADB 安装、完整故障排查、协议架构与源码编译）：
- [技术文档与故障排查（docs/TECHNICAL.md）](docs/TECHNICAL.md)
- [Windows 专项使用与构建说明（windows/README.md）](windows/README.md)

<a id="acknowledgments"></a>

## 鸣谢与技术引用（Acknowledgments & References）

> 本项目早期面向 Redmi G Pro 27U 的底层硬件通信协议、寄存器直写链路及蓝牙/ADB 双通道基础工程框架，均由前辈开发者先行攻克并开源；**MiDisplay** 在此基础上持续演进为通用多显示器控制与多机协同平台，完善了视觉体系、跨平台双机协同、光学屏幕校准及开箱即用封装。谨以学术文献引用的方式，向以下原创项目及其核心技术贡献致以诚挚谢意：

- **`[1]` HanHan666666. *MonitorSwitch: Redmi G Pro 27U 控制工具 (`redmi-g-pro-27u-monitorswitch`)*. GitHub Repository, MIT License.**
  <https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch>
  - **引用与继承说明**：本项目最初派生（Fork）自该仓库，继承了其跨平台（macOS SwiftUI 菜单栏 + Windows C++/WinRT & WinUI 3 托盘 + Android 纯 Java 侧载服务）的核心架构与关键原创突破：
    - **BLE 低功耗蓝牙断网控制协议与伴侣服务（`com.monitorswitch.ble`）**：设计了免系统蓝牙配对弹窗的自定义 GATT 服务（`7E3A0001-9B4C-4F12-A8D5-6C1E2B3A4D00`）、应用层 `AUTH <token>` 鉴权、GATT Notify 状态同步与 ADB 一键配对部署链路；
    - **自研 `VolDirectTool` 系统级音量直写方案**：针对固件 `media_session` 写入假成功及 shell `AppOps` 权限校验限制，首创经 `TvService` 拉起 `app_process`、通过 `ActivityThread.systemMain()` 获取 `system` 上下文直调 `AudioManager.setStreamVolume` 的一步到位音量控制路径；
    - **BLE + 无线 ADB 双通道低延迟择优与故障转移框架**，以及键盘媒体键拦截与连按加速状态机。

- **`[2]` YiHoooong. *Mimonitor_Toolbox: Redmi G Pro 27U 显示器工具箱*. GitHub Repository, MIT License.**
  <https://github.com/YiHoooong/Mimonitor_Toolbox>
  - **引用与底层技术溯源**（亦为文献 `[1]` 所引用的底层硬件逆向与控制基石）：
    - **MTK 硬件寄存器直写工具 `MtkDirectTool.jar` 与调光/控光生效机制**：攻克了仅写 Android `settings` 无法改变物理亮度的固件限制，确立了「MTK 底层寄存器直写（`g_disp__disp_back_light` / `g_video__vid_local_dimming`）→ `PIC_MODE_CHANGED` 画质管线刷新广播 → `settings` 记账」的核心生效链路，以及 SDR / HDR 独立画面模式槽位映射；
    - **小米电视 `TvService`（`mitv.internal.ITvService`）系统命令调用约定与切源协议**：揭示了非 Root 固件下通过 `service call TvService 3` 配合 `${IFS}` 空格编码执行特权命令的方法，以及 `EXTSRC_PLAY` 外部输入源切换 Intent 与物理接口 ID（`HDMI1=23, HDMI2=24, DP=29, USB-C=30`）映射；
    - **`AdbGuardian` 显示器端后台保活与 STR 待机唤醒实践**：提供空壳 `AccessibilityService` 进程提权、监听 `mitv.action.STR_BOOT_COMPLETED` 休眠唤醒广播、`persist.appcontrol_w_mask` 待机白名单掩码及 `AlarmManager` 兜底唤醒方案。

- **`[3]` Google LLC. *Android SDK Platform-Tools (`adb`)*. Apache License 2.0.**
  <https://developer.android.com/tools/releases/platform-tools>
  - **引用说明**：macOS 与 Windows 发布包随附官方 `adb` 组件，用于局域网智能显示器扫描、首次蓝牙服务一键部署及 Wi-Fi 热备通信通道。

## 开源许可

本项目遵循 [MIT License](LICENSE) 开源发布，并完整保留对上游项目 `[1]` 及内置组件 `[2]`（MIT License）、`[3]`（Apache License 2.0）的原始版权与许可声明。
