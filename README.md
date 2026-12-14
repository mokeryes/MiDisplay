<div align="center">
  <img src="Assets/Logo.png" alt="MiDisplay Logo" width="120" height="120">
  <h1>MiDisplay</h1>
  <p>
    专为 <strong>Redmi 显示器 G Pro 27U</strong> 打造的桌面控制中心 ——<br>
    在电脑上直接切信号源、调背光与音量、切画面模式与 MiniLED 控光，告别机身背部摇杆与遥控器。
  </p>

  <p>
    <a href="https://github.com/mokeryes/MiDisplay/releases"><img src="https://img.shields.io/github/v/release/mokeryes/MiDisplay?style=flat-square&color=FF6900" alt="Latest Release"></a>
    <a href="https://github.com/mokeryes/MiDisplay/releases"><img src="https://img.shields.io/badge/macOS-13%2B%20Universal-0066FF?style=flat-square&logo=apple" alt="macOS 13+ Universal"></a>
    <a href="https://github.com/mokeryes/MiDisplay/releases"><img src="https://img.shields.io/badge/Windows-10%2F11%20x64-0078D4?style=flat-square&logo=windows" alt="Windows 10/11 x64"></a>
    <a href="LICENSE"><img src="https://img.shields.io/github/license/mokeryes/MiDisplay?style=flat-square" alt="License"></a>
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
    <sub>基于 <a href="https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch">MonitorSwitch</a> 与 <a href="https://github.com/YiHoooong/Mimonitor_Toolbox">Mimonitor_Toolbox</a> 的底层开源成果构建 · <a href="#acknowledgments">鸣谢与技术引用</a></sub>
  </p>
</div>

---

## ✨ 功能亮点

- **一键切换信号源（带双机端口归属徽标）**：`DP` / `HDMI 1` / `HDMI 2` 即点即切，自动识别并标注各接口所连主机（macOS / Windows），支持多屏同步切源与自定义全局切源热键（软 KVM）。
- **异机分屏防越界（自动软断开与即时重连）**：双电脑共享双屏（「一屏 Mac + 一屏 Windows」）时，切往另一台电脑的显示器会自动从本机显示拓扑中临时软断开，**彻底杜绝鼠标滑入看不见的「幽灵副屏」及应用窗口隐身**；切回本机端口时 **0ms 自动重连并恢复原横竖屏排布**（内置防全黑保护与退出自动恢复，可在设置中开关）。
- **键盘原生亮度 / 音量键同步**：直接按键盘亮度键、音量键调节显示器背光与扬声器音量，**默认静默隐藏显示器自带的全屏音量条 UI**（可在设置中按需恢复）。
- **画面模式与 MiniLED 精密控光**：面板内直接切换「标准 / 游戏 / 电影」模式及 MiniLED 控光档位（关 / 低 / 中 / 高）。
- **原生多屏与横竖屏智能配对**：鼠标指针停在哪块屏幕，快捷键就自动调节哪台显示器；支持同型号双显示器按横屏/竖屏物理方向智能配对与交叉自愈，内置可视化物理选屏及主面板一键 **`⇄ 互换对应`**。
- **蓝牙 + Wi-Fi 双通道热备（支持 Mac + Windows 双机共存）**：macOS 与 Windows 双端均开箱内置 `adb` 与多主机版显示器服务包，无需安装任何命令行工具，一键完成配对（自动保留已有配对 Token、支持多达 4 台电脑同时保持蓝牙连接不互踢），日常自动择优低延迟通道。
- **菜单栏 / 托盘极简常驻秒开**：纯单色图标融入系统栏，**左键** 0ms 秒开 Liquid Glass 控制面板，**右键**随时按需开关「画面与控光 / 屏幕开关 / 显示拓扑」模块，单屏用户也能保持极致精简。
- **一键重建显示拓扑（macOS 多屏救星）**：针对 Apple Silicon Mac 同时外接双 4K 高刷显示器（如 `HDMI + DP` 混接、重启/唤醒或先后插线）时常见的「其中一台无信号不亮屏」问题，无需反复插拔视频线，面板内一键 **「重建显示拓扑」** 即可从软件层面重握手点亮双屏；内置屏幕开关还具备**拔掉全部外接屏自动恢复 MacBook 内屏**的防全黑保护。

## 🖥️ 支持设备与环境

| 显示器型号 | 支持状态 |
|---|---|
| **Redmi 显示器 G Pro 27U**（2025 款 · 160Hz） | ✅ 已实测支持 |
| **Redmi 显示器 G Pro 27U**（2026 款 · 144Hz） | ✅ 已实测支持 |

- **macOS**：`macOS 13.0+`（Apple Silicon & Intel 通用包）
- **Windows**：`Windows 10 1809+ / Windows 11`（x64）

## ⚠️ 使用前须知

> [!IMPORTANT]
> **局域网环境要求**：请保持 **显示器与 Mac（或电脑）处于同一局域网下**（连接同一路由器或同一 Wi-Fi，且未开启访客网络或 AP 隔离），以确保局域网自动发现、无线 ADB 连接及一键部署蓝牙服务正常工作。

### macOS 必备系统权限

首次打开 MiDisplay 时，引导页会统一请求以下三项系统权限。若不小心错过弹窗，可随时前往 **「系统设置 → 隐私与安全性」** 对应项中手动开启：

| 系统权限 | 用途说明 |
|---|---|
| **本地网络（内网）权限** | 用于扫描发现并连接同一局域网内的显示器（无线 ADB 通道及一键部署蓝牙服务）。 |
| **蓝牙权限** | 用于通过低功耗蓝牙（BLE）与显示器建立通信并发送控制指令。 |
| **辅助功能（macOS 27 为「设备控制和数据访问」）** | 用于接管键盘原生亮度键 / 音量键，并识别当前鼠标指针所在的屏幕以精准控制对应显示器。 |

> [!NOTE]
> **关于无线控制延迟的客观说明**：由于本软件通过 **Wi-Fi（局域网 ADB）或蓝牙（BLE）** 无线方式控制显示器（而非传统视频线直连），在调节亮度、音量或切换信号源 / 画面模式时，**必然存在一定的无线通信与硬件响应延迟**。这属于无线控制方式的正常现象，请在使用前知悉并接受。

## 🚀 快速开始

### 1. 打开显示器的开发者模式与 ADB 调试

1. 用显示器遥控器进入 **设置 → 关于**，选中 **产品型号** 连续按确认键 **5～7 次**，直到屏幕提示「您已处于开发者模式」。
2. 返回 **设置 → 账号与安全**，将 **ADB 调试** 设为 **允许**。
3. 确认显示器与电脑连接在**同一个局域网**（同一路由器 / Wi-Fi，且未开启 AP 隔离）。

### 2. 下载并安装软件

1. 前往 [Releases 页面](https://github.com/mokeryes/MiDisplay/releases) 下载最新版 `MiDisplay-*-macOS.pkg` 双击安装（自动退出运行中的旧版、直接覆盖升级并重启，**无需先卸载旧软件**；也提供便携包 `MiDisplay-*-macOS.zip`，已内置 `adb` 与显示器端服务包，旧版配置自动无损迁移）。后续版本亦可在软件 **「设置 → 通用与快捷键 → 软件更新」** 中点击 **「一键更新」** 原地升级。
2. 若首次打开提示「无法验证开发者」或「已损坏」，前往 **系统设置 → 隐私与安全性** 页面底部点击 **「仍要打开」** 即可；也可直接在终端执行一行命令移除下载隔离属性：`xattr -cr /Applications/MiDisplay.app`。

<details>
<summary>Windows 用户点此查看安装方式（开箱即用，无需另装 adb）</summary>

1. 前往 [Releases 页面](https://github.com/mokeryes/MiDisplay/releases) 下载 `MiDisplay-*-Windows-x64-Setup.exe` 双击安装（当前用户安装，无需管理员权限，支持直接覆盖升级；也提供免安装便携版 `MiDisplay-*-Windows-x64.zip`）。安装包与便携包均已**内置 Windows App SDK、VC++ 运行库、官方 `adb.exe` 与显示器端 `MiDisplayBLE.apk`**，无需手动安装任何依赖。
2. 打开软件设置，软件会自动扫描局域网内的显示器 IP（支持开启 `sing-box` / Clash 等 TUN 代理环境下精准过滤虚拟网段并握手验真），拖拽或点击 IP 胶囊绑定屏幕后，首次通过 ADB 连接在显示器弹窗选择 **「始终允许」**，再点击 **「通过 ADB 一键配置（推荐）」** 即可启用蓝牙通道。后续版本可在 **「设置 → 通用与快捷键 → 软件更新」** 中一键静默升级。更多细节参阅 [Windows 专项说明](windows/README.md)。

</details>

### 3. 授权并配置显示器

1. 首次打开 `MiDisplay` 时会先弹出 **「系统权限」引导**，依次完成 **本地网络、蓝牙、辅助功能** 全部 3 项授权后，点击 **「进入显示器设置」**。
2. 在 **「显示器设置」** 左侧屏幕列表中选择外接显示器（软件会自动列出全部屏幕，并将扫描到的显示器 IP 关联到对应屏幕；若多屏 IP 对应反了，可直接**用鼠标拖动屏幕上的 IP 胶囊调整对应关系**；显示器名称默认沿用系统识别名，也可随时自定义修改）。
3. 先启用并连接验证 **「无线 ADB」**（显示器弹出调试授权提示时，用遥控器选择 **「始终允许」**）。
4. 随后点击下方 **「蓝牙（BLE）」开关**，在弹出菜单中选择 **「通过 ADB 一键配置（推荐）」**，即可自动完成蓝牙服务部署与配对（配对完成后，即使关闭无线 ADB 或断开显示器 Wi-Fi，蓝牙通道仍可独立保持开启使用）。

<p align="center">
  <img src="docs/images/macos-settings.png" alt="MiDisplay 显示器设置" width="720">
</p>

<details>
<summary>想让 AI 助手替你完成第 2、3 步？</summary>

完成第 1 步后，把下面这段话发给 Claude Code、Codex 等 AI 助手即可：

```text
请按照 https://github.com/mokeryes/MiDisplay/blob/main/docs/AGENT-SETUP.md
帮我安装并配置 MiDisplay。我的显示器 IP 是 <显示器 IP>。
```

</details>

## 📖 日常使用

| 常见操作 | 使用方式 |
|---|---|
| **打开控制面板 / 模块开关** | 左键点击顶部菜单栏（Windows 为右下角系统托盘）的 MiDisplay 图标打开控制面板；macOS 右键点击图标可按需开关「画面与控光 / 屏幕开关 / 显示拓扑」模块 |
| **切换信号源与多屏同步** | 点击 `DP` / `HDMI 1` / `HDMI 2`（自动展示接口对应的 macOS / Windows 主机徽标）；多台显示器时可开启右上角 **「多屏同步」** 一键同切 |
| **双机分屏防鼠标/窗口越界** | 默认开启 **「异机分屏自动软断开拓扑」**（可在「设置 → 通用与快捷键」开关）：屏幕切给另一台电脑且本机仍有可见屏时自动临时软断开，切回本机端口时自动重连恢复排布 |
| **调节背光与扬声器音量** | 拖动滑块或直接按键盘亮度 / 音量键调节（松手/停手防抖单次直写，稳定无闪烁），点击喇叭图标静音；正常状态下按键盘亮度减最低停在 `1%`，松手后再次按住 3 秒可彻底熄屏（`0%`，不断开显示拓扑），单击任一亮度键即可恢复至 `10%`；默认静默隐藏显示器自带全屏音量条 UI（可在设置中恢复） |
| **切换画面模式与 MiniLED 控光** | 展开面板中的 **「画面与控光」**，切换标准 / 游戏 / 电影模式与控光档位（关 / 低 / 中 / 高） |
| **键盘接管与全局热键** | 首次启动默认开启键盘亮度 / 音量键接管；可在 **「设置 → 通用与快捷键」** 调整、录制全局切源热键或开启开机自启 |
| **双屏指针对应反了** | 点击主面板「屏幕开关」右上角的 **`⇄ 互换对应`** 一键纠正，或在「设置 → 显示器」点击 **「识别屏幕」** |
| **单独开启或关闭某块屏幕** | 使用主面板下方的 **「屏幕开关」**（macOS）；关闭 MacBook 内屏外接使用时，拔掉全部外接显示器会自动恢复点亮内屏 |
| **双外接屏其中一台无信号不亮（macOS）** | 若该显示器已熄屏待机，先用遥控器按电源键点亮屏幕（停在主页或设置页均可），再点击主面板「屏幕开关」卡片底部的 **「重建显示拓扑」** 即可免插拔恢复双屏显示 |

## ❓ 常见问题与技术文档

- **首次打开提示「无法验证开发者」或「已损坏」？**
  开源个人项目未接入 Apple 公证服务，请前往 **系统设置 → 隐私与安全性** 底部点击 **「仍要打开」** 放行一次；也可在终端执行 `xattr -cr /Applications/MiDisplay.app` 移除下载隔离属性后直接打开。
- **扫描不到显示器 IP 或连接超时？**
  请确认显示器已开启「ADB 调试」，且与电脑处于同一局域网（非访客网络、未开启 AP 隔离）；也可以在显示器网络设置中查看 IP 后手动填入。
- **键盘亮度键或音量键按了没反应？**
  请检查 **系统设置 → 隐私与安全性 → 辅助功能**（macOS 27 中文系统名为 **「设备控制和数据访问」**）中是否已启用 `MiDisplay`；若你从早期临时（ad-hoc）签名版本首次升级到稳定签名版本，删除旧条目后重新添加授权一次即可，后续同证书版本更新将永久保留授权。
- **双屏环境下，鼠标在左屏却调节到了右屏？**
  直接点击主面板「屏幕开关」右上角的 **`⇄ 互换对应`** 按钮即可一键对调绑定关系。
- **Apple Silicon Mac 通过 `HDMI + DP` 连接双 4K 显示器时，其中一台无信号不亮？**
  若黑屏显示器已熄屏待机，先用遥控器按电源键点亮屏幕，再点击主面板「屏幕开关」底部的 **「重建显示拓扑」**，软件会自动触发端口重握手，无需插拔视频线即可恢复双屏显示。

更多深度内容（U 盘免 ADB 安装、完整故障排查、底层通信协议原理与源码编译）：
- 📘 **[技术文档与故障排查（docs/TECHNICAL.md）](docs/TECHNICAL.md)**
- 🪟 **[Windows 专项使用说明（windows/README.md）](windows/README.md)**

<a id="acknowledgments"></a>

## 🙏 鸣谢与技术引用（Acknowledgments & References）

> 本项目的底层硬件通信协议、寄存器直写链路及蓝牙/ADB 双通道基础工程框架，均由前辈开发者先行攻克并开源；**MiDisplay** 主要在此基础上进行了一些视觉美化、多屏与横竖屏交互打磨及开箱即用封装。谨以学术文献引用的方式，向以下原创项目及其核心技术贡献致以诚挚谢意：

- **`[1]` HanHan666666. *MonitorSwitch: Redmi G Pro 27U 控制工具 (`redmi-g-pro-27u-monitorswitch`)*. GitHub Repository, MIT License.**
  <https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch>
  - **引用与继承说明**：本项目直接派生（Fork）自该仓库，继承了其跨平台（macOS SwiftUI 菜单栏 + Windows C++/WinRT & WinUI 3 托盘 + Android 纯 Java 侧载服务）的核心架构与关键原创突破：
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
  - **引用说明**：macOS 发布包随附官方通用架构 `adb` 组件，用于局域网设备扫描、首次蓝牙服务一键部署及 Wi-Fi 热备通信通道。

## 📄 开源许可

本项目遵循 [MIT License](LICENSE) 开源发布，并完整保留对上游项目 `[1]` 及内置组件 `[2]`（MIT License）、`[3]`（Apache License 2.0）的原始版权与许可声明。
