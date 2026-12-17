# MiDisplay for Windows

MiDisplay 的原生 Windows 跨平台客户端，采用 **C++20 / C++/WinRT + WinUI 3** 构建，以桌面右下角系统托盘图标 + Smoked Obsidian Liquid Glass 弹出面板运行：统一支持**任意 DDC/CI 外接显示器控制**、**单机 / 多机光学屏幕校准**、**多机协同（Soft KVM 跨屏键鼠 + 双向并行文件传输）**，并完整保留 **Redmi 显示器 G Pro 27U** 的蓝牙（BLE 断网直连）+ 无线 ADB 双通道硬件深度控制。

## 双端能力对照

| 功能 | macOS 版 | Windows 版 |
|---|---|---|
| 托盘 / 菜单栏图标与 0ms 秒开面板 | MenuBarExtra / NSPanel | WinUI 3 无边框窗口贴托盘弹出，关闭窗口自动回收 UI 进程（常驻托盘 < 10 MiB） |
| 通用 DDC/CI 外接显示器控制 | ✅ IOKit / DDC 亮度、音量与切源 | ✅ `dxva2` / Monitor Configuration API 亮度、音量与切源 |
| 单机多屏光学屏幕校准 & 独立工作区 | ✅ 免 TCC 权限、支持 iPad Sidecar、独立落盘 | ✅ 全屏光学标尺校准、解绑 100% 保留本机毫米偏移、支持最多 16 屏拓扑 |
| 休眠唤醒拓扑防坍塌冻结 | ✅ 休眠 12s / 唤醒 8s 拓扑冻结 | ✅ 休眠 12s / 唤醒 8s 拓扑冻结 + HiDPI 安全毫米换算 |
| 多机协同 Soft KVM（跨屏键鼠） | ✅ `⌃+⌘` 触发，支持 Mac↔Win 异构与 Mac↔Mac 同构直通 | ✅ `Ctrl+Alt` 触发，支持 Win↔Mac / Win↔Win 同构直通、2.5ms 高精度 `WaitableTimer`、UAC 安全桌面自动逃生、ArmedLocal 首帧修饰键 FIFO 中和 |
| 跨设备并行文件传输（拖拽 + 剪贴板） | ✅ 多任务并行、单任务暂停/继续/取消、`renamex_np` 无覆盖落盘 | ✅ 多任务并行、悬浮胶囊多行进度与单任务暂停/继续/取消、`MoveFileExW(..., 0)` 零覆盖原子提交 |
| 信号源切换 + 纯文字主机标识 | ✅ 单色等宽 `mac` / `win` 徽标（零第三方商标） | ✅ 单色等宽 `mac` / `win` 徽标（零第三方商标） |
| Redmi G Pro 27U 无线深度控制 | ✅ BLE + 无线 ADB 双通道择优、MiniLED / 画面模式 | ✅ 原生 C++/WinRT 免配对 BLE GATT + 内置 `adb.exe` / `MiDisplayBLE.apk` 一键部署 |
| 异机分屏自动软断开拓扑 | ✅ 自动软断开与防全黑保护 | ✅ 会话态 CCD 软断开（不改写系统持久化多屏数据库），退出/崩溃自动恢复 |
| 键盘音量键 / 全局快捷键 | ✅ | ✅ `WH_KEYBOARD_LL` 低开销钩子、连按加速、Alt 临时调系统音量与独立亚克力音量浮层 |
| 应用内一键软件更新 | ✅ SHA-256 强校验原地覆盖重启 | ✅ SHA-256 强校验直拉安装程序覆盖升级 |
| 配置持久化与旧版迁移 | `display_workspace.json` + `peer_identity.json` | `HKCU\Software\Wuhan\MiDisplay`（自动无损迁移旧版 `MonitorSwitch` 配置） |
| 开机自启与提权运行 | ✅ | ✅ 支持普通用户开机自启与单次 UAC 提权计划任务自启（兼容电池供电模式） |

## 运行环境要求

- `Windows 10 1809 (17763)` 或更高 / `Windows 11`，`x64`
- **通用 DDC/CI 与单机多屏校准**：无需任何额外依赖，开箱即用。
- **多机协同（Soft KVM / 文件传输）**：两台电脑位于同一局域网（建议放行 MiDisplay 专用网络入站防火墙规则）；若需控制管理员权限前台窗口，可在设置中开启「以管理员权限自启」。
- **Redmi G Pro 27U 无线增强**：蓝牙模式需具备 BLE 适配器，无线 ADB 模式需显示器开启「ADB 调试」并与电脑同局域网（安装包与便携包均已内置官方 `adb.exe` 与 `MiDisplayBLE.apk`）。

## 下载安装与升级

从 [GitHub Releases](https://github.com/mokeryes/MiDisplay/releases) 下载 `MiDisplay-*-Windows-x64-Setup.exe` 直接双击安装或覆盖升级。程序安装到当前用户的 `%LOCALAPPDATA%\Programs\MiDisplay`，无需管理员权限，自动释放内置 `adb` 文件锁并保留全部配置与开机自启偏好。

便携版为 `MiDisplay-*-Windows-x64.zip`，解压后运行 `MiDisplay.exe`。安装包和便携包均已内置 Windows App SDK、Visual C++ 运行库、官方 `adb.exe`、硬件直写 JAR 与显示器端 `MiDisplayBLE.apk`。已安装版本亦可在 **「设置 → 通用与快捷键 → 软件更新」** 中经 SHA-256 强校验一键静默覆盖升级。

## 从源码构建

需要 Visual Studio 2022（「使用 C++ 的桌面开发」工作负载）+ Windows 11 SDK `10.0.22621`。首次构建会从 nuget.org 还原 Windows App SDK（约 300 MB，仅一次）。

```powershell
cd windows
.\build.ps1                    # Release x64
.\build.ps1 -Configuration Debug
```

产物在 `windows\build\<Configuration>\`，包含 Windows App SDK 运行时。用于分发时请运行打包脚本，以一并附带 Visual C++ 运行库：

```powershell
# 需安装 Inno Setup 6.3+ 并使用 PowerShell 7 运行
.\package.ps1                    # 自动读取根目录 VERSION.txt 中的版本号
```

`windows\dist\` 会生成安装程序、便携 ZIP 和 SHA-256 校验文件，可用 `-IsccPath` 指定 `ISCC.exe` 路径。

重新生成应用图标（仓库已内置最新图标，仅修改矢量源码时需要）：

```powershell
python tools\make_icon.py
```

## 混合云端发布说明

`.github/workflows/release-windows.yml` 在推送正式版本标签 `vX.Y.Z`（或手动 `workflow_dispatch`）时自动在 `windows-2022` 节点构建、执行安装/覆盖升级/卸载及托盘常驻内存（`< 10 MiB`）冒烟测试，并自动将 Windows 安装包、便携 ZIP 与校验文件合流至对应 GitHub Release。

## 实现架构要点

- **双进程低常驻设计**：常驻进程（`TrayHost` + `AppState` + `SoftKvmEngine` + `PeerLink` + `ClipboardAndFileSync`）仅运行轻量 Win32 消息循环与底层通信，私有工作集 < 10 MiB；仅在打开面板、设置、校准或进度浮层时按需拉起 WinUI 3 UI 进程，全部窗口隐藏后自动回收 XAML 与亚克力资源。
- **SoftKvmEngine**：专用钩子线程（2.5ms 高精度 `WaitableTimer` + `MsgWaitForMultipleObjectsEx`）+ 独立 `SendInput` 注入线程（队列积压折叠保护鼠标平滑度且绝不丢键）；支持 UAC 安全桌面 `OpenInputDesktop` 异常探测逃生与 ArmedLocal 首次点击/滚轮 FIFO 修饰键中和。
- **ClipboardAndFileSync / BulkFrameScheduler**：16 槽并发令牌表、多流分片公平调度与 `0x2A` 双向暂停/继续协议；接收端支持子目录与大小写折叠冲突保护，落盘使用 `::MoveFileExW(..., 0)` 零覆盖原子提交（冲突时有界重试 16 次）。
- **PeerLayout / AppState**：独立持久化本机校准毫米偏移与 `rememberedOrigins`，解绑双机时调用 `StripRemotePeerDisplaysOnUnpair` 仅移除远端屏；休眠唤醒期间启用 12s / 8s 拓扑冻结窗口防抖。
- **Adb / Device / BLE**：`CreateProcessW` 双管道并发防死锁 + 互斥串行设备 I/O；原生 C++/WinRT BLE GATT 断网直连 + MTK/VolDirect 寄存器直写双通道择优。
- **VolumeKeys & VolumeHud**：`WH_KEYBOARD_LL` 纯状态机配对连按加速 + 350ms 合并写入队列 + 独立不抢焦点亚克力浮层。
