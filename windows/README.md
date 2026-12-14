# MiDisplay for Windows

Redmi 显示器 G Pro 27U 的 Windows 托盘控制工具：切换信号源（DP / HDMI 1 / HDMI 2，带连接主机系统徽标与全局软 KVM 热键）、异机分屏自动软断开拓扑防越界、调节背光与音量、切换画面模式与 MiniLED 精密控光——支持**蓝牙（BLE 断网直连）**与**无线 ADB** 双通道主备自动择优，并支持管理多台显示器。

这是 macOS 版的原生复刻，使用 **C++20 / C++/WinRT + WinUI 3**，以桌面右下角托盘图标 + 弹出面板的形式运行。

## 功能对照

| 功能 | macOS 版 | Windows 版 |
|---|---|---|
| 托盘 / 菜单栏图标状态 | ✅ | ✅ 动态绘制，随任务栏明暗反色 |
| 弹出面板 | MenuBarExtra(.window) | WinUI 3 无边框窗口，贴托盘图标弹出 |
| 蓝牙（BLE）断网控制通道 | ✅ | ✅ 原生 C++/WinRT 免系统配对 GATT 直连、8 位设备短 ID 精准绑定 |
| BLE + 无线 ADB 双通道主备路由 | ✅ | ✅ 按实测 RTT 自动选最低延迟通道，主通道异常自动故障转移 |
| 多显示器配置与快速切换 | ✅ | ✅ 支持添加/删除多台显示器，>= 2 台时面板顶部显示切换栏 |
| 通过 ADB 一键配对蓝牙 | ✅ | ✅ 支持自动安装 `MiDisplayBLE.apk`（放入同目录或 `Assets\`，兼容旧名 `MonitorSwitchBLE.apk`）及广播写入 Token 读回短 ID |
| 信号源切换 + 主机系统徽标 | ✅ | ✅ 自动同步并标注各端口所连主机（macOS / Windows）及当前源勾选 |
| 异机分屏自动软断开拓扑 | ✅ | ✅ 屏幕切往其他电脑且本机仍有可见屏时自动会话态 CCD 软断开（不改写系统持久化多屏数据库），切回本机 0ms 即时重连，退出/崩溃自动恢复 |
| 全局切源与亮度快捷键（软 KVM） | ✅ | ✅ 支持自定义全局切源与亮度增减快捷键 |
| 画面模式与 MiniLED 精密控光 | ✅ | ✅ 标准 / 游戏 / 电影模式与四档控光 |
| 背光 1–100（BLE / MTK 寄存器直写） | ✅ | ✅ 含长按 3 秒 `0%` 纯黑熄屏状态机 |
| 音量 0–100（BLE / VolDirectTool 直写 + keyevent 回退） | ✅ | ✅ 默认静默隐藏显示器全屏音量条 UI |
| 静音 | ✅ | ✅ |
| 接管键盘音量键 | ✅ | ✅ 离线回退系统、Alt 临时调系统、连按加速和音量浮层 |
| 自动重连 + 退避保护 | ✅ | ✅ BLE 指数退避（含 `rate_limited` 30s 退避）+ ADB 后台探测 |
| 应用内一键软件更新 | ✅ | ✅ SHA-256 强校验静默覆盖升级 |
| 配置存储与旧版迁移 | UserDefaults | `HKCU\Software\Wuhan\MiDisplay`（自动从旧版 `HKCU\Software\Wuhan\MonitorSwitch` 与单设备 `DeviceAddress` 无损迁移） |
| 单实例 | 系统保证 | 命名互斥量 + 托盘窗口消息 |
| 开机自启 | ✅ | ✅ 设置中开启，登录后自动驻留托盘 |
| 托盘右键菜单 | ✅ | ✅ 模块显隐开关 / 刷新 / 设置… / 退出 |

## 要求

- Windows 10 1809（17763）或更高 / Windows 11，x64
- **蓝牙模式（推荐，可关闭显示器 Wi-Fi 断网使用）**：本机具备 BLE 蓝牙适配器，显示器端已运行 `MiDisplayBLE.apk`（包名保持 `com.monitorswitch.ble`）
- **无线 ADB 模式（或用于首次一键配对蓝牙）**：显示器已开启「网络 ADB 调试」且与电脑同一局域网。安装包与便携包**已内置官方 `adb.exe`**（开箱即用，无需单独安装 Android platform-tools）。

## 下载安装与升级

从 [GitHub Releases](https://github.com/mokeryes/MiDisplay/releases) 下载 `MiDisplay-*-Windows-x64-Setup.exe` 直接双击安装或覆盖升级。程序安装到当前用户的 `%LOCALAPPDATA%\Programs\MiDisplay`，无需管理员权限，自动释放内置 `adb` 文件锁并保留全部配置与开机自启偏好。

便携版为 `MiDisplay-*-Windows-x64.zip`，解压后运行 `MiDisplay.exe`。安装包和便携包均已内置 Windows App SDK、Visual C++ 运行库、官方 `adb.exe`、硬件直写 JAR 与显示器端 `MiDisplayBLE.apk`。已安装版本亦可在 **「设置 → 通用与快捷键 → 软件更新」** 中经 SHA-256 强校验一键静默覆盖升级。

## 从源码构建

需要 Visual Studio 2022（「使用 C++ 的桌面开发」工作负载）+ Windows 11 SDK 10.0.22621。首次构建会从 nuget.org 还原 Windows App SDK 1.8（约 300 MB，仅一次）。

```powershell
cd windows
.\build.ps1                    # Release x64
.\build.ps1 -Configuration Debug
```

产物在 `windows\build\<Configuration>\`，包含 Windows App SDK 运行时。用于分发时请运行打包脚本，以一并附带 Visual C++ 运行库。

安装 [Inno Setup 6.3+](https://jrsoftware.org/isdl.php)，使用 PowerShell 7 打包：

```powershell
.\package.ps1                    # 读取 VERSION.txt 中的版本号
.\package.ps1 -Version 1.1.0
```

`windows\dist\` 会生成安装程序、便携 ZIP 和 SHA-256 校验文件。`-IsccPath` 可指定 `ISCC.exe` 的路径。

## 自动打包与发布

`.github/workflows/release-windows.yml` 在推送 `main`、Windows 相关 PR、手动运行时自动构建并上传安装包。非标签构建的包版本带 `-dev.<run number>`。流程会实际测试安装、覆盖安装与卸载，并检查面板、设置与音量浮层全部关闭后 WinUI 进程是否退出、托盘的私有工作集是否低于 10 MiB。

发布 Windows 版本时推送标签：

```powershell
git tag windows-v1.1.0
git push origin windows-v1.1.0
```

构建与安装测试通过后，安装包、便携包和校验文件会自动出现在 GitHub Releases。后续版本更新 `VERSION.txt`，并使用新的标签；无需修改工作流。

应用图标：

```powershell
python tools\make_icon.py      # 生成 Assets\AppIcon.ico（仓库已包含，改图标时才需要）
```

## 使用

1. 显示器上开启「网络 ADB 调试」（设置 → 账号与安全 → ADB 调试）
2. 首次启动自动弹出 ADB 设置窗口，填入显示器地址（如 `192.168.1.100:5555`，端口可省略）
3. 显示器首次连接会弹出授权，用遥控器选「始终允许」
4. 左键托盘图标开/合面板；右键托盘图标有快捷菜单
5. 需要开机自启时，打开「设置」并开启「开机自启」；开关立即生效，与「保存地址」相互独立。关闭开关即可移除启动项

6. 在「设置」开启「接管键盘音量键」，音量±和静音键即可控制在线显示器；默认关闭，立即生效并保存。按住 Alt 可临时调节系统音量，Ctrl / Shift 组合键也保留给系统。显示器离线或音量尚未读回时，按键交给系统处理
7. 慢按每次 ±1，连按 / 长按自动加速到 ±2 / ±5；停手 350ms 后合并下发最终音量。静音通过同一写入队列设为 0，再次按静音键恢复之前的音量

## 实现说明

- **Adb.cpp**：`CreateProcessW` + `CREATE_NO_WINDOW` + stdout/stderr 双管道并发读取（避免 64KB 管道写满死锁）+ 超时强杀；所有设备 I/O 用互斥量串行化，等价于 macOS 版的串行 `DispatchQueue`。`tvServiceRun` 保留 `${IFS}` 字面量编码约定。
- **Device.cpp**：Mtk（寄存器背光）与 VolDirect（音量直写）通道与 macOS 版逐条对齐；jar 从 exe 同目录（或 `Assets\` 子目录）push 到设备。
- **AppState.cpp** 在托盘线程管理设备状态。后台 ADB 工作通过 Win32 消息队列回传结果。调节音量或背光后暂时忽略设备返回的旧值，避免滑块跳回。
- **TrayIcon.cpp**：`Shell_NotifyIcon` + 隐藏消息窗口；图标用 GDI+ 以 32bpp ARGB 绘制（display / display-slash / ? / !），响应 `TaskbarCreated` 与主题切换。
- **MainWindow**：`OverlappedPresenter` 去边框/标题栏、置顶、不进 Alt+Tab；Win11 用 `DWMWA_WINDOW_CORNER_PREFERENCE` 圆角，Win10 用 `SetWindowRgn` 兜底；面板位置由 `Shell_NotifyIconGetRect` 计算，点击别处（窗口失活）自动收起。
- **App**：纯 C++ 界面通过 `IXamlMetadataProvider` 转交 WinUI 控件元数据，并合并 `XamlControlsResources`，使用系统 Fluent 控件模板。
- **SettingsWindow**：原生 WinUI 3 `TextBox` + `InfoBar` + 强调按钮，支持选择、复制粘贴、输入法、回车保存 / Esc 取消；校验 IPv4 地址和端口，保存失败时就地提示。
- **VolumeKeys / VolumeKeyPolicy**：专用消息线程通过 `WH_KEYBOARD_LL` 拦截音量±和静音键，钩子中只分类并投递动作；其他按键全部放行。纯状态机配对按下/松开，防止在线状态或修饰键变化时路由混乱，长按静音只触发一次。
- **VolumeSyncQueue**：滑块、音量键和静音共用单个写入线程；350ms 尾次合并、三轮延迟校验后才回退 keyevent，旧目标的校验可中断，旧结果不会覆盖新目标。
- **VolumeHud**：首次调节音量时才创建的 WinUI 3 浮层，标明正在控制的显示器，采用原生 Slider、系统强调色、Fluent 音量图标和 DWM 圆角阴影。独立 Base Acrylic 控制器保持不抢焦点时的亚克力材质；关闭透明效果或高对比度模式由系统回退。浮层位于当前屏幕底部，不激活、不拦截鼠标，1.4 秒后隐藏。
- **Startup**：原生 `ToggleSwitch` 管理当前用户 `HKCU\Software\Microsoft\Windows\CurrentVersion\Run` 中的 `MiDisplay` 启动项，路径带引号；读取失败时禁用开关，写入失败时恢复原状态。安装升级保留启动偏好，卸载仅移除指向当前安装目录的启动项。
- **布局**：托盘面板采用快捷设置式信号源磁贴；背光与音量滑块对齐，左侧扬声器按钮用于静音。窗口按客户区测量和缩放，避免底栏被非客户区边框裁切。
- **窗口边缘与位置**：整个面板使用客户区绘制，Windows 11 的圆角和阴影由 DWM 统一处理。打开时按托盘所在屏幕的任务栏边缘定位，并固定本次显示的锚点；展开或收起隐藏图标抽屉、轮询刷新、操作滑块都不会让面板跟随图标跳动。
- **背景材质**：面板与设置窗口使用系统 `DesktopAcrylicBackdrop`；内容背景透明，保留系统亚克力的模糊、透色和噪点，面板底栏仅增加轻微分层。材质深浅与关闭透明效果时的纯色回退由系统管理。
- **常驻开销**：托盘、轮询和键盘监听在 Win32 消息循环中运行。打开面板、设置或音量提示时，托盘按需启动 WinUI 界面进程。所有窗口隐藏约 1–2 秒后，托盘回收该进程，释放 XAML、亚克力与图形资源。设备命令和轮询继续由托盘进程处理。
