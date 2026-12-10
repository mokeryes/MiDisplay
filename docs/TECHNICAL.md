# MonitorSwitch 技术文档

面向开发者与想了解实现细节的用户。安装与日常使用请看 [README](../README.md)（[English](../README.en.md)）。

- [从源码构建与发布](#从源码构建与发布)
- [目录结构](#目录结构)
- [蓝牙配对 Token 与安全](#蓝牙配对-token-与安全)
- [一键蓝牙配置与 `monitorswitch://` 链接](#一键蓝牙配置与-monitorswitch-链接)
- [原理](#原理)

## 从源码构建与发布

构建环境：

| 目标 | 需要 |
|---|---|
| macOS 应用 | Xcode 或 Command Line Tools（`swiftc`），无需 Xcode 工程 |
| 显示器端 APK | JDK 21 + Android SDK 命令行工具（`platforms;android-34`、`build-tools;34.0.0`），无需 Android Studio 或 Gradle |
| Windows 应用 | Visual Studio 2022（「使用 C++ 的桌面开发」）+ Windows 11 SDK 10.0.22621 |

### macOS

从 [Releases](https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch/releases) 下载 `MonitorSwitch-*-macOS.zip`，解压后将 `MonitorSwitch.app` 拖入「应用程序」文件夹。发布页同时提供 SHA-256 校验文件。

从源码构建与测试：

```bash
./test.sh           # 运行 macOS Core 单元测试（无需 Xcode）
./build.sh          # 产出 build/MonitorSwitch.app（默认自动用本机 "MonitorSwitch Dev" 证书，无则回退 ad-hoc 签名）
./install.sh        # 构建并安装到 /Applications，然后启动
```

> 提示：如果开启了「接管键盘音量键」并频繁本地重新编译安装，可在「钥匙串访问」中创建一个名为 `MonitorSwitch Dev` 的本地自签名代码签名证书；`build.sh` 会自动使用它签名，覆盖安装后不再需要反复重新勾选辅助功能权限。

macOS 版本号由根目录的 `VERSION.txt` 管理。推送 `macos-v1.3.1` 这样的标签会自动构建并发布 macOS ZIP、显示器端 `MonitorSwitchBLE-*.apk` 及对应 SHA-256 校验文件，标签版本须与 `VERSION.txt` 一致。

### 显示器端蓝牙 APK（Android）

推荐直接从 [Releases](https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch/releases) 下载 `MonitorSwitchBLE-*.apk`，使用 U 盘、文件管理器或任意电视安装工具安装到显示器。

从源码构建与（可选）ADB 一键安装：

```bash
./android/build-apk.sh                    # 产出签名包 android/build/MonitorSwitchBLE.apk（自动打入 MtkDirectTool / VolDirectTool）
./android/install-apk.sh <显示器IP> [Token]  # 可选：经 ADB 一次性完成安装、权限授予、省电白名单与无障碍保活开启（不指定 Token 时自动生成 8 位随机 Token 并在结尾打印）
```

### Windows

从 [Releases](https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch/releases) 下载 `MonitorSwitch-*-Windows-x64-Setup.exe` 安装。安装程序按当前用户安装，创建开始菜单入口，并支持卸载；无需管理员权限。也可下载 `Windows-x64.zip`，解压后运行 `MonitorSwitch.exe`。

安装包和便携包均包含 Windows App SDK 与 Visual C++ 运行库。ADB 仍需单独安装（见「要求」）。

从源码构建：

```powershell
cd windows
.\build.ps1                 # Release x64
# 或 .\build.ps1 -Configuration Debug
```

产物：`windows\build\Release\MonitorSwitch.exe`，同目录下的 DLL / jar 需一起拷贝（整个 `Release` 目录即可使用）。

使用 PowerShell 7 和 [Inno Setup 6.3+](https://jrsoftware.org/isdl.php) 生成安装包：

```powershell
.\windows\package.ps1
# 或指定版本：.\windows\package.ps1 -Version 1.1.0
```

打包产物位于 `windows\dist\`：安装程序、便携 ZIP、SHA-256 校验文件。发布流程会验证安装、覆盖安装、WinUI 面板启动与卸载。

GitHub Actions 在推送 `main`、提交 Windows 相关 PR 或手动运行时自动构建，包可从 Actions 的 Artifacts 下载。推送 `windows-v1.1.0` 这样的标签会自动创建 Windows Release；`v*` 标签同时触发原有 macOS 发布流程。

应用图标由 `python windows\tools\make_icon.py` 生成（仓库已包含生成好的 `AppIcon.ico`，只有想改图标时才需要重跑）。

## 目录结构

```
macos/                     macOS 版（SwiftUI，Core / App 分层）
  Sources/Core/            无 UI 核心模块：Config / BleProtocol / BleClient / Adb / Device / 步进加速 / 音量键策略 / 尾次合并写入队列
  Sources/App/             应用层：MonitorSwitchApp / @MainActor AppState / EventTap / HUD / 面板与设置
  Tests/                   macOS Core 单元测试（零依赖，仅需 CommandLineTools）
android/                   显示器端蓝牙服务 APK（纯 Java，零第三方依赖，com.monitorswitch.ble）
  src/.../BleControlService.java        BLE GATT Server、Token 鉴权、前台服务与唤醒恢复
  src/.../MonitorController.java        本机切源、背光直写、音量/静音与 JAR 部署
  src/.../TvServiceBridge.java          本机 TvService Binder 调用封装
  src/.../KeepAliveAccessibilityService.java / BootReceiver.java  无障碍与 STR/开机保活
  src/.../MainActivity.java             首次启动权限引导、状态与 Token 展示页
  build-apk.sh / install-apk.sh         纯 Android SDK CLI 构建脚本与可选 ADB 一键部署脚本
build.sh / test.sh / install.sh  macOS 构建 / 测试 / 安装脚本
windows/                   Windows 版（C++/WinUI 3）
  MonitorSwitch.vcxproj    项目文件（NuGet：Microsoft.WindowsAppSDK 1.8）
  App.h / App.cpp         应用入口：轮询定时器、托盘图标、单实例
  MainWindow.h / .cpp      托盘弹出面板（信号源 / 背光 / 音量）
  SettingsWindow.h / .cpp  ADB 地址设置窗口
  Adb.cpp                  adb 进程封装：参数转义、管道并发读取、超时强杀、串行化
  Device.cpp               Mtk / VolDirect 通道与音量解析
  AppState.cpp             状态机、轮询、设备动作（音量直写 + keyevent 回退）
  TrayIcon.cpp             Shell_NotifyIcon + GDI+ 动态绘制图标
  Config.cpp               注册表读写、地址规范化
  Assets/                  内嵌设备端 jar 与应用图标
  build.ps1                构建脚本
  package.ps1              安装包 / 便携包 / 校验文件打包脚本
  installer/               Inno Setup 安装程序定义
```

## 蓝牙配对 Token 与安全

- 全新安装的 APK 首次启动会生成 8 位随机数字 Token，并显示在显示器端状态页。
- 从旧版覆盖升级的显示器为保持已有配对，仍沿用旧版公开的默认 Token `MonitorSwitchBLE`；状态页会给出警告，建议点击「生成新的随机配对 Token」后到 Mac 端更新。
- 每条蓝牙连接只允许尝试一次 AUTH，失败即断开；累计 5 次失败后显示器端锁定 30 秒（期间返回 `rate_limited`，Mac 端会自动退避重连）。
- Token 在应用层明文传输，定位是防止邻近设备误连与随手控制，不等同于加密配对。
- 发布包必须使用固定签名密钥：发布流程在缺少仓库 Secret `ANDROID_KEYSTORE_BASE64`（及 `ANDROID_KEY_ALIAS` / `ANDROID_KEYSTORE_PASS` / `ANDROID_KEY_PASS`）时会直接失败，避免用临时密钥发布导致用户无法覆盖升级。
- APK 的 `versionName` / `versionCode` 由 `android/build-apk.sh` 依据根目录 `VERSION.txt` 注入。

## 一键蓝牙配置与 `monitorswitch://` 链接

- 发布版 macOS 应用内置了显示器端 APK（`Contents/Resources/MonitorSwitchBLE.apk`）。本地构建时，`build.sh` 会在 `android/build/MonitorSwitchBLE.apk` 存在时把它一并打入。
- 设置页与引导页的「通过 ADB 一键启用蓝牙」由 `macos/Sources/Core/BleProvisioner.swift` 实现：安装 APK → 授予权限与保活 → 由 Mac 端生成随机 Token 并通过广播写入 → 从广播结果读回设备短 ID → 写入应用配置。已有的非默认 Token 会沿用。
- 写 Token 的广播会直接拉起蓝牙服务，通常不需要打开 APK 界面；仅当服务未启动时才打开一次并随后切回原信号源。
- 外部程序可用 `open "monitorswitch://provision?adb=<IP[:端口]>&name=<名称>"` 触发同一流程。地址只接受 IPv4 字面量，链接不携带任何密钥，执行前必须经用户在对话框中确认。
- 面向 AI 助手的完整步骤见 [AGENT-SETUP.md](AGENT-SETUP.md)。

## 原理

本项目在底层设备控制与显示器端保活上多处借鉴并感谢开源项目 **[YiHoooong/Mimonitor_Toolbox](https://github.com/YiHoooong/Mimonitor_Toolbox)**（MIT License）：

- 切源命令（`EXTSRC_PLAY`）、信号源 ID 映射与寄存器直写背光三步流程；
- 内嵌其开源的寄存器读写工具 `MtkDirectTool.jar`（MIT）；
- 借系统 `TvService`（`mitv.internal.ITvService`）执行本机系统命令的 `${IFS}` 空格编码约定；
- 蓝牙伴侣 APK 的电视端保活与休眠恢复机制借鉴了其 `AdbGuardian` 的实践经验（空壳 `AccessibilityService` 提升进程优先级、`mitv.action.STR_BOOT_COMPLETED` 监听小米电视 STR 待机唤醒、`persist.appcontrol_w_mask` 待机保护位与 `AlarmManager` 兜底检查）。

核心设备控制路径如下：

```
# 切信号源（ID: 23=HDMI1  24=HDMI2  29=DP  30=USB-C）
am start -a com.xiaomi.mitv.tvplayer.EXTSRC_PLAY \
  -n com.xiaomi.mitv.tvplayer/.ExternalSourceActivity --ei input <ID> -f 0x10000000

# 当前源读取
settings get global mitv.tvplayer.hdmi.last.source
# 背光三步：寄存器直写 → 广播刷新 → settings 记账
#   MtkDirectTool set g_disp__disp_back_light <N>
#   am broadcast -a com.xiaomi.mitv.action.PIC_MODE_CHANGED --ei picmode 7
#   settings put global picture_backlight / xiaomi_picture_backlight <N>
```

**蓝牙断网链路（macOS）**：Mac 端通过 Core Bluetooth 扫描自定义 GATT Service UUID（`7E3A0001-9B4C-4F12-A8D5-6C1E2B3A4D00`），无系统蓝牙配对弹窗直连并通过应用层 `AUTH <token>` 鉴权后下发单行指令；显示器端侧载 APK（`com.monitorswitch.ble`）在本地直接执行 `AudioManager` 或通过本机 `TvService` Binder 触发切源、背光寄存器直写与音量直写，再经 GATT Notify 回传真实状态，全程无需局域网和 Wi-Fi。

注意：这台固件上存在「写账不动物件」的坑——`media_session --set` 返回成功但**不会真正改音量**（假成功；shell 直写通道被阉，连借 system uid 走 `cmd` 也会因 AppOps 包归属校验抛异常）；背光只写 `settings put` 也**不会改变实际亮度**，必须走寄存器直写。本项目已替你踩过这些坑。

音量的解法是自研 [`VolDirectTool`](../Assets/VolDirectTool.java)（约 60 行，源码随仓库）：经 TvService 的 `app_process` 以 system 身份运行，`Looper.prepareMainLooper()` + `ActivityThread.systemMain()` 拿到 system context 后直调 `AudioManager.setStreamVolume`——这正是小爱同学设音量的同一条路，一次调用瞬时生效。构建它只需 `javac` + Google Maven 的 r8.jar（d8），无需 Android SDK。

Windows 版完全复用同一套设备命令；与 macOS 版的实现差异主要在宿主层：用 `CreateProcessW` + 双管道并发读取 + 超时强杀代替 `Process`，用互斥量串行化设备 I/O（等价于 macOS 的串行 `DispatchQueue`），用注册表代替 `UserDefaults`，用 Win32 托盘 + WinUI 3 无边框窗口代替 `MenuBarExtra`。
