# MonitorSwitch

**简体中文** | [English](README.en.md)

在电脑上直接控制 **Redmi 显示器 G Pro 27U**：切换信号源、调节背光和音量，不用再摸显示器背后的按键或找遥控器。

| macOS | Windows 托盘 |
| :---: | :---: |
| <img src="screenshot-macos.png" alt="MonitorSwitch macOS 控制面板" width="360"> | <img src="screenshot-windows.png" alt="MonitorSwitch Windows 托盘面板" width="360"> |

## 功能

- 🔀 **切换信号源**：DP / HDMI 1 / HDMI 2 / USB-C，一键切换
- 🔆 **调节背光**与 🔊 **音量、静音**：拖动滑块即时生效
- ⌨️ **键盘按键直控**：用键盘的音量键调节显示器，macOS 还支持亮度键
- 🔵 **蓝牙模式**（macOS）：显示器无需联网，响应更快
- 🖥 **多台显示器**（macOS）：分别配置、快速切换
- ⏻ **屏幕开关**（macOS）：单独关闭或打开任意一块屏幕，包括 MacBook 内置屏

## 支持情况

| | macOS | Windows |
|---|:---:|:---:|
| 系统要求 | macOS 13 及以上 | Windows 10 1809 及以上，x64 |
| 无线 ADB 连接 | ✅ | ✅ |
| 蓝牙连接 | ✅ | — |
| 多显示器、屏幕开关 | ✅ | — |

| 显示器型号 | 状态 |
|---|---|
| Redmi G Pro 27U 2025 款 | ✅ 已实测 |
| Redmi G Pro 27U 2026 款 | 🔶 理论可用，欢迎反馈 |

## 选择连接方式

| | 蓝牙（推荐） | 无线 ADB |
|---|---|---|
| 适用平台 | macOS | macOS、Windows |
| 显示器端 | 需安装一个小应用 | 无需安装 |
| 显示器联网 | 不需要 | 需与电脑在同一局域网 |
| 电脑端 | 无额外依赖 | 需安装 `adb` |
| 响应速度 | 更快 | 较快 |

macOS 上两种方式可以同时开启，应用会自动选用更快的一种，另一种作为备用。

## 快速开始

所有安装包都在 [Releases 页面](https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/releases) 下载。

### macOS · 蓝牙模式（推荐）

你只需要动手做第 1 步，其余可以[交给 AI 助手](#交给-ai-助手)。

1. 在显示器上打开 **设置 → 账号与安全 → ADB 调试**，并确保显示器与 Mac 在同一局域网。
2. 在 Mac 上安装 adb：`brew install android-platform-tools`
3. 下载 `MonitorSwitch-*-macOS.zip`，解压后把 `MonitorSwitch.app` 拖入「应用程序」并打开。
4. 在引导中填入显示器的 IP 地址，点击「通过 ADB 一键启用蓝牙」。
5. 显示器弹出授权提示时，用遥控器选择「始终允许」。

应用会自动在显示器上安装蓝牙服务并完成配对。连接成功后，显示器可以关闭 Wi-Fi 使用。

<details>
<summary>不想用 ADB？用 U 盘手动安装</summary>

1. 下载 `MonitorSwitchBLE-*.apk`，拷到 U 盘并插到显示器上，在文件管理器中打开并安装。
2. 打开「MonitorSwitch BLE」，用遥控器允许蓝牙权限，记下屏幕上的 **设备 ID** 和 **配对 Token**。
3. 在 Mac 的 MonitorSwitch 中开启「蓝牙」，点击「扫描附近」选择该设备 ID，填入 Token。

</details>

### macOS · 无线 ADB 模式

1. 在 Mac 上安装 adb：`brew install android-platform-tools`
2. 在显示器上打开 **设置 → 账号与安全 → ADB 调试**，并确保显示器与 Mac 在同一局域网。
3. 下载 `MonitorSwitch-*-macOS.zip`，解压后把 `MonitorSwitch.app` 拖入「应用程序」。
4. 打开应用，按引导开启「无线 ADB」，填入显示器的 IP 地址。
5. 显示器弹出授权提示时，用遥控器选择「始终允许」。

### Windows

1. 在电脑上安装 adb（[Android platform-tools](https://developer.android.com/tools/releases/platform-tools)）。
2. 在显示器上打开 **设置 → 账号与安全 → ADB 调试**，并确保显示器与电脑在同一局域网。
3. 下载 `MonitorSwitch-*-Windows-x64-Setup.exe` 并安装。
4. 首次启动时填入显示器的 IP 地址。
5. 显示器弹出授权提示时，用遥控器选择「始终允许」。

## 交给 AI 助手

如果你在用 Claude Code、Codex 之类的 AI 编程助手，可以让它完成安装和配置。先在显示器上打开 ADB 调试，然后把下面这段话发给它：

```text
请按照 https://github.com/mokeryes/redmi-g-pro-27u-monitorswitch/blob/main/docs/AGENT-SETUP.md
帮我安装并配置 MonitorSwitch。我的显示器 IP 是 <显示器 IP>。
```

过程中你只需要在显示器和 Mac 上点几次授权。

## 日常使用

| 想做的事 | 操作 |
|---|---|
| 打开控制面板 | 点击菜单栏图标（macOS）或托盘图标（Windows） |
| 切换信号源 | 在面板中点击目标信号源 |
| 调节背光、音量 | 拖动面板中的滑块 |
| 用键盘调节 | 在设置中开启「接管键盘音量键」；macOS 还可开启「接管键盘亮度键」 |
| 临时调节电脑自身的音量、亮度 | 按住 Option（macOS）或 Alt（Windows）再按键 |
| 切换控制的显示器（macOS） | 点击面板顶部的显示器名称 |
| 关闭或打开某块屏幕（macOS） | 使用面板中的屏幕开关 |
| 添加显示器、修改连接方式 | 打开「设置…」 |

在 macOS 上使用键盘按键时，应用会调节**鼠标所在的那块显示器**；鼠标在 MacBook 内置屏上时，按键仍然控制 Mac 本身。

## 常见问题

**首次打开提示无法验证开发者（macOS）**
此应用未经 Apple 公证。到 系统设置 → 隐私与安全性，在页面底部点击「仍要打开」。

**键盘按键不起作用（macOS）**
在 系统设置 → 隐私与安全性 → 辅助功能 中允许 MonitorSwitch。

**蓝牙搜不到显示器**
确认显示器上的「MonitorSwitch BLE」已打开过一次并已授权蓝牙，状态页显示蓝牙服务正常。

**提示 Token 验证失败**
核对 Mac 端填写的 Token 与显示器状态页显示的是否一致。

**无线 ADB 连不上（macOS）**
在 系统设置 → 隐私与安全性 → 本地网络 中允许 MonitorSwitch，然后在应用中点击「重启 ADB」。

**显示器待机后蓝牙断开**
在显示器的「MonitorSwitch BLE」中开启无障碍保活，并关闭电池优化。

**屏幕被关闭后想全部恢复（macOS）**
点击面板中的「全部开启」；退出应用时也会自动恢复。

## 开发与技术细节

```bash
./test.sh                  # 运行 macOS 单元测试
./build.sh                 # 构建 macOS 应用
./android/build-apk.sh     # 构建显示器端 APK
```

Windows 构建、目录结构、蓝牙协议与实现原理见 [技术文档](docs/TECHNICAL.md) 和 [Windows 说明](windows/README.md)。

## 致谢

底层的显示器控制方式源自开源项目 [YiHoooong/Mimonitor_Toolbox](https://github.com/YiHoooong/Mimonitor_Toolbox)（MIT），本项目内嵌了其 `MtkDirectTool.jar`。

## 许可

[MIT](LICENSE)
