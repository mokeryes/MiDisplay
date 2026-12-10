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

  <img src="screenshot-macos.png" alt="MiDisplay 控制面板" width="380">
</div>

---

## ✨ 功能亮点

- **一键切换信号源**：`DP` / `HDMI 1` / `HDMI 2` / `USB-C` 即点即切，支持多屏同步切源与自定义全局热键。
- **键盘原生亮度 / 音量键同步**：直接按键盘亮度键、音量键实时步进调节显示器背光与扬声器音量，**默认静默隐藏显示器自带的全屏音量条 UI**（可在设置中按需恢复）。
- **画面模式与 MiniLED 精密控光**：面板内直接切换「标准 / 游戏 / 电影」模式及 MiniLED 控光档位（关 / 低 / 中 / 高）。
- **原生多屏与横竖屏适配**：鼠标指针停在哪块屏幕，快捷键就自动调节哪台显示器；内置可视化物理选屏、主面板一键 **`⇄ 互换对应`** 以及自动跟随屏幕旋转方向的显示器图标。
- **蓝牙 + Wi-Fi 双通道热备**：macOS 版开箱内置 `adb` 与显示器端服务包，无需安装任何命令行工具，一键完成配对，日常自动择优低延迟通道。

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
| **辅助功能（辅助操作）权限** | 用于接管键盘原生亮度键 / 音量键，并识别当前鼠标指针所在的屏幕以精准控制对应显示器。 |

> [!NOTE]
> **关于无线控制延迟的客观说明**：由于本软件通过 **Wi-Fi（局域网 ADB）或蓝牙（BLE）** 无线方式控制显示器（而非传统视频线直连），在调节亮度、音量或切换信号源 / 画面模式时，**必然存在一定的无线通信与硬件响应延迟**。这属于无线控制方式的正常现象，请在使用前知悉并接受。

## 🚀 快速开始

### 1. 打开显示器的开发者模式与 ADB 调试

1. 用显示器遥控器进入 **设置 → 关于**，选中 **产品型号** 连续按确认键 **5～7 次**，直到屏幕提示「您已处于开发者模式」。
2. 返回 **设置 → 账号与安全**，将 **ADB 调试** 设为 **允许**。
3. 确认显示器与电脑连接在**同一个局域网**（同一路由器 / Wi-Fi，且未开启 AP 隔离）。

### 2. 下载并安装软件

1. 前往 [Releases 页面](https://github.com/mokeryes/MiDisplay/releases) 下载最新版 `MiDisplay-*-macOS.zip`，解压后将 `MiDisplay.app` 拖入「应用程序」并打开（已内置 `adb` 与显示器端服务包，无需安装命令行工具；旧版用户升级时配置自动无损迁移）。
2. 若首次打开提示「无法验证开发者」，前往 **系统设置 → 隐私与安全性** 页面底部点击 **「仍要打开」** 即可。

<details>
<summary>Windows 用户点此查看安装方式</summary>

1. 如需使用无线 ADB 或通过 ADB 一键配置蓝牙，请先安装 `adb`（在终端运行 `winget install Google.PlatformTools`，或下载解压 [Android platform-tools](https://developer.android.com/tools/releases/platform-tools)）。
2. 前往 [Releases 页面](https://github.com/mokeryes/MiDisplay/releases) 下载并运行 `MiDisplay-*-Windows-x64-Setup.exe`（也提供免安装便携版 `MiDisplay-*-Windows-x64.zip`）。
3. 打开软件设置，通过无线 ADB 或蓝牙（BLE）连接显示器；首次通过 ADB 连接时在显示器弹窗选择 **「始终允许」**。更多细节可参阅 [Windows 专项说明](windows/README.md)。

</details>

### 3. 授权并一键配对显示器

1. 首次启动按引导页依次完成 **本地网络、蓝牙、辅助功能** 三项权限授权。
2. 在自动扫描列表中点选识别到的 **显示器 IP**（或手动输入 IP），点击 **「通过 ADB 一键启用蓝牙」**。
3. 显示器屏幕弹出调试授权提示时，用遥控器选择 **「始终允许」**；等待自动配对并保存成功后，点击 **「完成设置」** 即可开始使用。
4. 若桌面连接了多台同款显示器，配对时可直接点选对应的**横屏 / 竖屏物理屏幕卡片**完成绑定。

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
| **打开控制面板** | 点击顶部菜单栏（Windows 为右下角系统托盘）的 MiDisplay 图标 |
| **切换信号源与多屏同步** | 点击 `DP` / `HDMI 1` / `HDMI 2` / `USB-C`；多台显示器时可开启右上角 **「多屏同步」** 一键同切 |
| **调节背光与扬声器音量** | 拖动滑块或直接按键盘亮度 / 音量键实时步进调节，点击喇叭图标静音；默认静默隐藏显示器自带全屏音量条 UI（可在设置中恢复） |
| **切换画面模式与 MiniLED 控光** | 展开面板中的 **「画面与控光」**，切换标准 / 游戏 / 电影模式与控光档位（关 / 低 / 中 / 高） |
| **键盘接管与全局热键** | 首次启动默认开启键盘亮度 / 音量键接管；可在 **「设置 → 通用与快捷键」** 调整、录制全局切源热键或开启开机自启 |
| **双屏指针对应反了** | 点击主面板「屏幕开关」右上角的 **`⇄ 互换对应`** 一键纠正，或在「设置 → 显示器」点击 **「识别屏幕」** |
| **单独开启或关闭某块屏幕** | 使用主面板下方的 **「屏幕开关」**（macOS） |

## ❓ 常见问题与技术文档

- **首次打开提示「无法验证开发者」？**
  开源个人项目未接入 Apple 公证服务，请前往 **系统设置 → 隐私与安全性** 底部点击 **「仍要打开」** 放行一次即可。
- **扫描不到显示器 IP 或连接超时？**
  请确认显示器已开启「ADB 调试」，且与电脑处于同一局域网（非访客网络、未开启 AP 隔离）；也可以在显示器网络设置中查看 IP 后手动填入。
- **键盘亮度键或音量键按了没反应？**
  请检查 **系统设置 → 隐私与安全性 → 辅助功能** 中是否已启用 `MiDisplay`；升级覆盖安装后如权限失效，取消勾选再重新勾选即可恢复。
- **双屏环境下，鼠标在左屏却调节到了右屏？**
  直接点击主面板「屏幕开关」右上角的 **`⇄ 互换对应`** 按钮即可一键对调绑定关系。

更多深度内容（U 盘免 ADB 安装、完整故障排查、底层通信协议原理与源码编译）：
- 📘 **[技术文档与故障排查（docs/TECHNICAL.md）](docs/TECHNICAL.md)**
- 🪟 **[Windows 专项使用说明（windows/README.md）](windows/README.md)**

## 📄 许可证与致谢

本项目基于 [MIT](LICENSE) 许可开源发布。特别致谢 [Mimonitor_Toolbox](https://github.com/YiHoooong/Mimonitor_Toolbox) 提供的早期探索与启发。
