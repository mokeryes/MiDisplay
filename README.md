# MonitorSwitch

**简体中文** | [English](README.en.md)

在电脑上直接控制 **Redmi 显示器 G Pro 27U**（2025 / 2026 款）：切换信号源、调节背光与音量，不用再摸显示器背后的按键或找遥控器。

<p align="center">
  <img src="screenshot-macos.png" alt="MonitorSwitch 控制面板" width="400">
</p>

## 开始使用

### 1. 打开显示器的开发者模式

1. 用显示器遥控器进入 **设置 → 关于**，选中 **产品型号** 连续按确认键 **5～7 次**，直到屏幕提示「您已处于开发者模式」。
2. 返回 **设置 → 账号与安全**，将 **ADB 调试** 设为 **允许**。
3. 确保显示器和电脑连接在同一个网络（Wi-Fi 或同一路由器），并在显示器的网络设置中记下它的 **IP 地址**（例如 `192.168.1.100`）。

### 2. 下载并安装软件

1. 打开 Mac 上的「终端」，运行下面这行命令安装连接工具 `adb`：

   ```bash
   brew install android-platform-tools
   ```

2. 前往 [Releases 页面](https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases) 下载最新版 `MonitorSwitch-*-macOS.zip`，解压后把 `MonitorSwitch.app` 拖入「应用程序」并打开。
3. 如果首次打开提示「无法验证开发者」，到 **系统设置 → 隐私与安全性** 页面底部点击 **「仍要打开」**。

<details>
<summary>Windows 用户点此查看安装方式</summary>

1. 安装 `adb`：在终端运行 `winget install Google.PlatformTools`，或下载解压 [Android platform-tools](https://developer.android.com/tools/releases/platform-tools)。
2. 前往 [Releases 页面](https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases) 下载并运行 `MonitorSwitch-*-Windows-x64-Setup.exe`。
3. 打开软件后填入显示器的 **IP 地址**，在显示器弹出的授权框中用遥控器选择 **「始终允许」** 即可使用。

</details>

### 3. 通过 ADB 设置显示器

1. 在首次启动的设置引导页中，找到下方的 **「无线 ADB 通道」**，填入显示器的 **IP 地址**。
2. 点击上方蓝牙卡片里的 **「通过 ADB 一键启用蓝牙」**。
3. 显示器屏幕弹出授权提示时，用遥控器选择 **「始终允许」**；Mac 弹出「本地网络」和「蓝牙」权限请求时，均点击 **「允许」**。
4. 等待自动配置完成后，点击窗口右下角的 **「完成设置」**。

设置完成后，日常会自动通过蓝牙控制显示器，显示器此后关闭 Wi-Fi 也能正常使用。

<details>
<summary>想让 AI 助手替你完成第 2、3 步？</summary>

完成第 1 步后，把下面这段话发给 Claude Code、Codex 等 AI 助手即可：

```text
请按照 https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/blob/main/docs/AGENT-SETUP.md
帮我安装并配置 MonitorSwitch。我的显示器 IP 是 <显示器 IP>。
```

</details>

## 日常使用

| 想做的事 | 操作方式 |
|---|---|
| 打开控制面板 | 点击顶部菜单栏（Windows 为右下角托盘）的 MonitorSwitch 图标 |
| 切换信号源 | 点击面板中的 `DP` / `HDMI 1` / `HDMI 2` / `USB-C` |
| 调节背光与音量 | 拖动对应滑块，点击喇叭图标可静音 |
| 用键盘亮度键、音量键调节 | 点击面板右上角齿轮进入「设置 → 通用与快捷键」开启按键接管（按住 `Option` / `Alt` 可临时调电脑自身） |
| 单独关闭或开启某块屏幕 | 使用面板下方的「屏幕开关」（macOS） |
| 添加第二台显示器 | 进入「设置 → 显示器」点击 `+`，重复第 3 步（macOS） |

## 技术支持与文档

连接不上、按键不生效、U 盘免 ADB 安装、支持机型、底层原理及源码构建，请查阅 **[技术文档与技术支持（docs/TECHNICAL.md）](docs/TECHNICAL.md)**。

本项目基于 [MIT](LICENSE) 许可发布，致谢 [Mimonitor_Toolbox](https://github.com/YiHoooong/Mimonitor_Toolbox)。
