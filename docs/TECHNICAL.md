# MiDisplay 技术文档与技术支持

主目录的 [README](../README.md)（[English](../README.en.md)）仅保留最简上手步骤；本文档集中说明**故障排查与技术支持**、兼容性范围、替代安装方式、安全机制、底层控制原理与源码构建流程。

## 目录

- [故障排查与技术支持](#故障排查与技术支持)
- [支持机型与平台范围](#支持机型与平台范围)
- [连接通道与替代安装方式](#连接通道与替代安装方式)
- [Windows 版详细说明](#windows-版详细说明)
- [一键蓝牙配置与 `midisplay://` 协议](#一键蓝牙配置与-midisplay-协议)
- [蓝牙配对 Token 与安全机制](#蓝牙配对-token-与安全机制)
- [底层控制与保活原理](#底层控制与保活原理)
- [从源码构建、测试与发布](#从源码构建测试与发布)
- [目录结构](#目录结构)
- [技术溯源与参考文献](#技术溯源与参考文献)

---

## 故障排查与技术支持

### 1. 显示器设置里找不到「ADB 调试」

- **尚未激活开发者模式**：用遥控器进入 **设置 → 关于**，选中 **产品型号** 连续按确认键 **5～7 次**，提示「您已处于开发者模式」后，返回 **设置 → 账号与安全** 即可看到 **ADB 调试**。
- **彻底断电重启后复位**：部分固件在显示器完全断电重启后会将 ADB 调试自动关闭。若仅使用无线 ADB 模式，重新打开即可；若已配置好 macOS 蓝牙通道，日常不依赖 ADB，不受此影响。

### 2. macOS 首次打开提示「无法验证开发者」或被拦截

发布包未经 Apple 公证。首次启动被拦截时，打开 **系统设置 → 隐私与安全性**，滑至页面底部点击 **「仍要打开」**。若提示「已损坏」或希望跳过拦截弹窗，可在终端运行 `xattr -cr /Applications/MiDisplay.app` 清除 Gatekeeper 下载隔离标记。

### 3. 点击「通过 ADB 一键启用蓝牙」或测试无线 ADB 失败

请按顺序排查：

1. **确认 `adb` 可用**：macOS 发布包已内置 `Contents/Resources/adb`（无需手动安装）；Windows 或自行源码跳过内置编译时可运行 `winget install Google.PlatformTools` / `brew install android-platform-tools`。
2. **macOS 本地网络权限未开启**：进入 **系统设置 → 隐私与安全性 → 本地网络**，开启 `MiDisplay`（若你在终端里手动跑 `adb`，也需开启对应终端应用的本地网络权限），随后在软件内点击「重启 ADB 并重试」。
3. **未在显示器上确认授权**：首次通过 ADB 连接时，显示器屏幕会弹出 RSA 授权框，需用遥控器勾选并点击 **「始终允许」**。
4. **网络隔离或 IP 变动**：确认电脑与显示器在同一局域网（未开启访客网络 / AP 隔离），并在显示器网络设置中核对当前 IP。

### 4. 一键启用蓝牙时提示「不同签名」

说明显示器上曾安装过使用其他密钥签名的 `com.monitorswitch.ble`（例如早期的本地自编译包）。在终端执行以下命令卸载旧包后，重新点击一键启用即可（会重新生成该显示器的设备 ID 与配对 Token）：

```bash
adb connect <显示器IP>:5555
adb -s <显示器IP>:5555 uninstall com.monitorswitch.ble
```

### 5. 蓝牙搜不到显示器，或待机唤醒后断连

- **系统蓝牙权限**：到 **系统设置 → 隐私与安全性 → 蓝牙** 确认已允许 `MiDisplay`。
- **服务未启动**：如果是手动安装的 APK，需在显示器上打开一次「MiDisplay BLE」并允许蓝牙权限，确认状态页显示服务运行中。
- **待机后断连**：显示器从深度待机（STR）唤醒后通常在数秒内自动重连；若未自动恢复，可点击面板右上角的刷新按钮（`⌘R`）。若频繁断连，可在显示器上打开「MiDisplay BLE」，按页面提示开启**无障碍保活**并**关闭电池优化**（通过 ADB 一键配置时已自动设置）。

### 6. 提示蓝牙 Token 验证失败

- 打开显示器上的「MiDisplay BLE」应用，核对状态页显示的 **配对 Token** 与 Mac 端该显示器设置中填写的 Token 是否一致，保存后会自动重连。
- 若连续 5 次鉴权失败，显示器端会临时锁定 30 秒（返回 `rate_limited`），Mac 端会自动退避并重试，等待半分钟即可。

### 7. 键盘亮度键或音量键不生效（macOS）

- 进入 **系统设置 → 隐私与安全性 → 辅助功能**（macOS 27 中文系统对应 **「设备控制和数据访问」**），允许 `MiDisplay`，然后在软件的「设置 → 通用与快捷键」中点击「重新检测」。
- 如果你从早期未签名的 ad-hoc 版本首次切换到稳定证书签名版本，需在列表中删旧重加授权最后一次；之后使用同一签名证书（本机 `Apple Development` / `MiDisplay Dev` 或 CI 稳定签名）更新时，macOS TCC 权限会自动保留，无需再次授权。
- 注意默认策略：鼠标指针位于 MacBook 内置屏上，或按住 `⌥ Option`（Windows 为 `Alt`）按键时，应用会自动放行给系统调节电脑自身的亮度/音量。

### 8. 屏幕被软件关闭后如何恢复（macOS）

- 在面板的「屏幕开关」卡片中点击 **「全部开启」**。
- 正常退出 `MiDisplay`（`⌘Q`）或下次启动应用时，软件也会自动恢复所有曾被软件断开的显示器；并且系统内置防全黑保护，始终至少保留一块开启的屏幕。

### 9. 重置配置与提交 Issue

- **配置存储位置**：
  - macOS：`UserDefaults`（域 `com.midisplay.app`，首次启动会自动从旧版 `com.wuhan.monitorswitch` 无损迁移）。如需彻底重置引导与配置，退出应用后执行：`defaults delete com.midisplay.app`。
  - Windows：注册表 `HKCU\Software\Wuhan\MiDisplay`（首次启动自动从旧版 `HKCU\Software\Wuhan\MonitorSwitch` 无损迁移；开机自启项位于 `HKCU\Software\Microsoft\Windows\CurrentVersion\Run\MiDisplay`）。
- **提交 Issue 建议附带信息**：操作系统版本、显示器款式与澎湃 OS 固件版本、使用的连接通道（蓝牙 / 无线 ADB），以及执行 `adb connect <显示器IP>:5555 && adb -s <显示器IP>:5555 get-state` 的输出（请注意不要在公开 Issue 中贴出你的蓝牙配对 Token）。

---

## 支持机型与平台范围

| 特性 | macOS | Windows |
|---|:---:|:---:|
| 系统要求 | macOS 13 及以上（Apple Silicon 与 Intel 通用包，内置 `adb`） | Windows 10 1809 及以上（x64） |
| 蓝牙（BLE）断网通道与双通道主备切换 | ✅ | ✅ |
| 无线 ADB 通道 | ✅ | ✅ |
| 多显示器管理 | ✅ | ✅ |
| 切换信号源、背光、音量与静音 | ✅ | ✅ |
| 画面模式（标准/游戏/电影）与精密控光（关/低/中/高） | ✅ | — |
| 键盘音量键接管、开机自启 | ✅ | ✅ |
| 键盘亮度键接管、全局切源快捷键与多屏同步切源（软 KVM） | ✅ | — |
| 独立屏幕开关、物理屏幕一键识别浮层、软件内检查更新 | ✅ | — |

| 显示器型号 | 兼容状态 |
|---|---|
| Redmi G Pro 27U **2025 款**（XMI27B3 / MiTV-MFFU1，出厂 HyperOS 2） | ✅ 已实测 |
| Redmi G Pro 27U **2026 款**（XMI3009，出厂 HyperOS 3） | ✅ 已实测 |

---

## 连接通道与替代安装方式

### 两种连接通道对比

| 维度 | 蓝牙（BLE）通道 | 无线 ADB 通道 |
|---|---|---|
| 支持平台 | macOS、Windows | macOS、Windows |
| 显示器端依赖 | 安装轻量服务 `MiDisplayBLE.apk`（包名保持 `com.monitorswitch.ble`，支持旧版直接覆盖升级） | 无需安装应用，开启 ADB 调试即可 |
| 日常联网要求 | **无需联网**（配置完成后显示器可关闭 Wi-Fi） | 需与电脑保持在同一局域网 |
| 电脑端日常依赖 | 无（macOS 一键配置亦已内置 `adb`） | macOS 已内置 `adb`；Windows 需安装 `adb` |
| 通信机制与延迟 | Core Bluetooth / WinRT BLE 长连接，延迟更低、跟手性更好 | 每次操作调用 `adb` 走局域网 |

在 macOS 与 Windows 上，同一台显示器均可以**同时启用蓝牙与无线 ADB**：
- 双通道均在线时，自动按实测 RTT 选择延迟更低的通道作为主通道（延迟相同或蓝牙尚未测出延迟时优先蓝牙），另一通道作为热备；
- 主通道执行失败时自动无缝切换到备用通道；
- 推荐用 ADB 完成一次性蓝牙部署，之后日常走蓝牙控制。

### 替代方案 A：用 U 盘手动安装显示器端 APK（全程不用 ADB）

如果你不想在电脑上安装 `adb`，也可以手动装包配对：

1. 从 [Releases](https://github.com/mokeryes/MiDisplay/releases) 下载 `MiDisplayBLE-*.apk`，拷入 U 盘并插到显示器 USB 接口，在显示器文件管理器中打开安装。
2. 在显示器上打开「MiDisplay BLE」，用遥控器允许蓝牙权限，记下屏幕状态页显示的 **设备 ID** 与 **配对 Token**（建议同时按页面提示开启无障碍保活并关闭电池优化）。
3. 打开 Mac 端 `MiDisplay` 的引导或设置，开启「蓝牙（BLE）通道」，点击「扫描附近」选中对应设备 ID，填入配对 Token 并保存。

### 替代方案 B：仅使用无线 ADB（显示器端不装任何 APK）

1. 完成显示器开启 ADB 调试，并在电脑安装 `adb`。
2. 在 `MiDisplay` 引导或设置中仅开启「无线 ADB 通道」，填入显示器 IP 地址并点击测试/保存。
3. 显示器屏幕弹出授权框时选择 **「始终允许」**。

---

## Windows 版详细说明

Windows 版为原生 C++/WinRT + WinUI 3 桌面托盘程序，同时支持**蓝牙（BLE）断网通道**、**无线 ADB 通道**、双通道延迟择优与**多显示器配置**。

<p align="center">
  <img src="../screenshot-windows.png" alt="MiDisplay Windows 托盘面板" width="340">
</p>

1. 安装 `adb`（`winget install Google.PlatformTools`，或将 [Android platform-tools](https://developer.android.com/tools/releases/platform-tools) 解压至 `PATH` / `C:\platform-tools` / 程序同目录）。
2. 从 [Releases](https://github.com/mokeryes/MiDisplay/releases) 下载 `MiDisplay-*-Windows-x64-Setup.exe`（按当前用户安装，无需管理员权限）或便携包 `MiDisplay-*-Windows-x64.zip`（均已内置 Windows App SDK 与 VC++ 运行库）。
3. 启动后填入显示器 IP 地址，在显示器上选择「始终允许」。
4. 左键点击右下角托盘图标打开控制面板，右键可刷新、打开设置（含开机自启、接管键盘音量键）或退出；按住 `Alt` 再按音量键可临时调节电脑自身音量。

更多 Windows 平台细节见 [windows/README.md](../windows/README.md)。

---

## 一键蓝牙配置与 `midisplay://` 协议

- 发布版 macOS 应用同时内置了 `Contents/Resources/adb`（Google 官方 universal 单文件二进制，Apache 2.0）与显示器端安装包 `Contents/Resources/MiDisplayBLE.apk`。
- 引导页与设置页内置非阻塞 POSIX `/24` 局域网并发端口探测（`LanScanner.swift`），可在约 1 秒内自动发现局域网中开启了 `5555` 端口的显示器。
- 点击「通过 ADB 一键启用蓝牙」（由 `macos/Sources/Core/BleProvisioner.swift` 实现）时，Mac 端通过 ADB 自动执行：安装 APK → 授予蓝牙权限、省电白名单与无障碍保活 → 由 Mac 生成随机配对 Token 并通过广播写入 → 从广播返回值读回 8 位设备短 ID → **自动落盘保存显示器配置**（若存在旧的非默认 Token 则自动沿用）。
- 外部脚本或 AI 助手可通过 URL Scheme 触发同一流程（同时向后兼容 `monitorswitch://provision`）：
  ```bash
  open "midisplay://provision?adb=<IP[:端口]>&name=<可选名称>"
  ```
  `adb` 参数仅接受 IPv4 字面量，URL 不携带任何密钥，且必须在弹窗中由用户本人点击确认后才会执行。面向 AI 编程助手的自动化部署手册见 [AGENT-SETUP.md](AGENT-SETUP.md)。

---

## 蓝牙配对 Token 与安全机制

- **随机初始 Token**：全新安装的 APK 首次启动会生成 8 位随机数字 Token 并展示在显示器状态页（旧版覆盖升级时保留原有配对，若仍为早期公开默认值 `MonitorSwitchBLE`，状态页会提示一键重新生成随机 Token）。
- **防暴力枚举**：每条 BLE 连接仅允许一次 `AUTH` 尝试，失败立即断开；累计 5 次失败后锁定 30 秒（期间返回 `rate_limited`）。
- **安全边界说明**：Token 在 BLE 应用层明文校验，设计目标是防止同一办公/居住环境下的邻近设备误连或随手控制，不等同于链路层加密配对。
- **固定发布签名**：GitHub Actions 发布流水线强制校验仓库签名密钥 Secret（`ANDROID_KEYSTORE_BASE64` 等），缺失时直接中止构建，杜绝临时密钥签名导致用户后续无法覆盖升级。

---

## 底层控制与保活原理

本项目派生自开源项目 **[HanHan666666/MonitorSwitch](https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch)**（见文献 `[1]`），并在底层控制命令与显示器端保活方案上溯源并致谢 **[YiHoooong/Mimonitor_Toolbox](https://github.com/YiHoooong/Mimonitor_Toolbox)**（见文献 `[2]`），完整技术归属详见文末 [技术溯源与参考文献](#技术溯源与参考文献)：

1. **信号源切换与读取**：
   ```sh
   # 切源（ID: 23=HDMI1, 24=HDMI2, 29=DP, 30=USB-C）
   am start -a com.xiaomi.mitv.tvplayer.EXTSRC_PLAY \
     -n com.xiaomi.mitv.tvplayer/.ExternalSourceActivity --ei input <ID> -f 0x10000000

   # 读取当前信号源
   settings get global mitv.tvplayer.hdmi.last.source
   ```
2. **背光调节（MTK 寄存器三步直写，松手/停手防抖单次下发）**：
   该固件仅修改 `settings put` 不会改变实际硬件背光，需经系统 `TvService`（`mitv.internal.ITvService`，采用 `${IFS}` 空格编码约定）调用内嵌的 `MtkDirectTool.jar`。为避免连续高频写寄存器引起闪烁，键盘/滑块调光采用松手/停手防抖单次直写方案；正常调节最低停在 `1%`，松手后再次长按亮度减 3 秒可下发 `0%` 彻底熄屏（不断开显示拓扑），单击任一亮度键即可恢复至 `10%`：
   - 寄存器直写：`MtkDirectTool set g_disp__disp_back_light <0..100>`
   - 广播刷新：`am broadcast -a com.xiaomi.mitv.action.PIC_MODE_CHANGED --ei picmode 7`
   - 系统记账：`settings put global picture_backlight <N>` 与 `xiaomi_picture_backlight <N>`
3. **画面模式与 MiniLED 精密控光**：
   - **画面模式**：自动识别 SDR 与 HDR 信号池（如标准 SDR `14` / HDR `18`、游戏 SDR `10` / HDR `16`、电影 SDR `9` / HDR `17`），通过 `settings put global picture_mode <target>` 切换并自动回读该模式下的背光与控光参数。
   - **精密控光（Local Dimming）**：经 `MtkDirectTool set g_video__vid_local_dimming <0..3> 3` 直写寄存器，同步记账 `picture_local_dimming` / `tv_picture_video_local_dimming` 并发送 `PIC_MODE_CHANGED` 广播刷新（`0=关, 1=低, 2=中, 3=高`）。BLE 协议通过可选 `pictureMode` / `localDimming` 字段与 `PICMODE` / `DIMMING` 命令保持 100% 向后兼容。
4. **音量一步直写与默认静默隐藏显示器自带 OSD（自研 [`VolDirectTool`](../Assets/VolDirectTool.java)）**：
   固件上 `media_session --set` 会假成功（返回成功但不改实际音量），shell 走 `cmd` 也会因 AppOps 包归属校验抛异常。
   - **默认静默调音量 / 静音（无显示器 OSD）**：为避免与桌面原生音量浮层（HUD）重复遮挡画面，macOS（`MiDisplay.showMonitorVolumeOsd`）与 Windows（`ShowMonitorVolumeOsd`）默认关闭显示器自带音量条，并在设置中提供「显示显示器自带音量条」开关。
   - **蓝牙模式**：BLE 协议扩展为 `VOLUME <0..100> [0|1]` 与 `MUTE [0|1]`（默认不传参数即 `showUi=0`，与旧版协议字节级 100% 兼容；开启开关时传 `1`，若旧版 APK 返回 `invalid_argument` 则自动无感回退旧格式）。APK 端优先调用本机 `AudioManager`（按需传 `0` 或 `FLAG_SHOW_UI`），未生效时回退 `VolDirectTool`。
   - **无线 ADB 模式**：通过 `TvService` 的 `app_process` 以 `system` 身份运行 `VolDirectTool.jar`（`set 3 <index> <0|1>` 与 `mute <0|1>`），`Looper.prepareMainLooper()` + `ActivityThread.systemMain()` 取得系统上下文后直调 `AudioManager.setStreamVolume` / `adjustStreamVolume`（与内置小爱同学同路径），一次调用瞬时生效且可静默不弹电视系统音量条；极端异常时回退 `keyevent`。
5. **蓝牙断网链路与待机保活（macOS / Windows + Android）**：
   - 桌面端通过 Core Bluetooth（macOS）或 C++/WinRT `Windows.Devices.Bluetooth`（Windows）扫描自定义 GATT Service UUID（`7E3A0001-9B4C-4F12-A8D5-6C1E2B3A4D00`），免系统配对弹窗直连，经 `AUTH <token>` 鉴权后收发单行指令并由 GATT Notify 推送实时状态。
   - 显示器端通过前台服务、空壳 `AccessibilityService` 提权、监听小米 STR 待机唤醒广播 `mitv.action.STR_BOOT_COMPLETED`、`persist.appcontrol_w_mask` 待机保护位与 `AlarmManager` 定时兜底，保障息屏/待机唤醒后服务持续可用。
6. **macOS 桌面体验增强**：
   - **全局切源热键与软 KVM**：基于 Carbon `RegisterEventHotKey` 实现免辅助功能权限的系统级切源热键，支持针对当前选中、鼠标所在屏或**全部在线显示器同步切源**。
   - **开机自启、屏幕识别与检查更新**：基于原生 `SMAppService.mainApp` 管理登录项；通过 `DisplayIdentifierOverlay` 在全部屏幕弹出标识卡片配合目标显示器轻微背光脉冲实现多台同型号显示器快速左右绑定；通过 `UpdateChecker` 跨双端 Release 标签精准匹配最新 macOS 安装包。
7. **Windows 低开销宿主架构**：
   - 常驻的 Win32 托盘进程仅负责轮询、键盘钩子（`WH_KEYBOARD_LL`）与互斥串行化的 `CreateProcessW` 双管道 ADB 调用；
   - 仅在打开面板、设置或音量 HUD 时按需拉起 WinUI 3 界面进程，窗口关闭约 1～2 秒后自动回收界面进程以释放 XAML 与图形内存。

### macOS 双 4K 高刷显示拓扑软重建与防全黑保护

- **Apple Silicon 双管道抢占机理**：如 M2 Pro 的 `AppleT602XDisplayCrossbar` 仅有两路外接显示管道（`dispext0` / `dispext1`），首台接入的 4K 144Hz/160Hz 显示器（无论原生 HDMI 2.1 还是 USB-C DP 1.4 DSC）默认分配 `dual pipe`（`is_dual=1`）独占双管道，导致后接入的第二台外接屏因 `no available UFP` 挂起无信号。
- **双向事件驱动闭环重握手（`HpdDirectTool.jar` + `TopologyRebuildEngine`）**：仅在用户手动点击「重建显示拓扑」时触发（零后台自动猜测）；通过 APK 自解压至 `/data/data/mitv.service/cache/HpdDirectTool.jar` 的带租约看门狗工具翻转当前占锁屏的 MTK EDID 版本寄存器（`hdmi_edid_version` 或 `dp_edid_version`）触发物理 HPD 脉冲释放双管道锁，待 `IOKit` + `CoreGraphics` 闭环观测到挂起屏幕上线稳态后立即归还租约，促使两台显示器收敛为各自 `single pipe`（双 4K 120Hz HiDPI），异常断连由设备端租约看门狗兜底回滚。
- **会话级软关闭防全黑自愈**：监听 `CGDisplayReconfigurationCallBack`、`NSWorkspace` 唤醒与 `IOPMrootDomain`（`AppleClamshellState`）开合盖事件，当全机活跃屏幕归零且不处于手动拓扑重建窗口时自动恢复软关闭的内置屏。

### 通用 DDC/CI、光学屏幕校准与多机协同架构（v2.8+）

- **通用外接屏 DDC/CI 与 JIT 权限模型**：macOS 通过原生 IOKit / DDC 通道、Windows 通过 `dxva2` Monitor Configuration API 实现任意外接显示器亮度、音量与信号源硬件控制；冷启动废除全量权限预热与后台局域网/蓝牙枚举，仅在用户触发对应功能时按需申请单项系统权限。
- **独立工作区与免 TCC 光学屏幕校准**：本机多屏物理毫米偏移独立落盘至 `display_workspace.json`（macOS）与注册表 `HKCU\Software\Wuhan\MiDisplay` 独立工作区（Windows），解绑双机时调用 `stripRemotePeerDisplaysOnUnpair` / `StripRemotePeerDisplaysOnUnpair` 仅移除远端屏并 100% 保留本机校准数据；macOS 单机校准基于非激活窗口与全局/本地只读事件监听实现零辅助功能（Zero-TCC）标尺直拖与 iPad Sidecar 纳管；系统休眠与唤醒阶段挂载 12s / 8s 拓扑冻结窗口（`WakeTopologyFreezeGate`）防瞬时残缺拓扑冲毁排列。
- **Soft KVM 引擎与跨机状态加固**：支持 `Mac ↔ Windows` 异构修饰键映射与 `Mac ↔ Mac` / `Windows ↔ Windows` 同构键位直通；Windows 端采用专用钩子线程（2.5ms 高精度 `CreateWaitableTimerExW` + `MsgWaitForMultipleObjectsEx`）与独立 `SendInput` 注入线程，内置 `OpenInputDesktop` UAC 安全桌面自动逃生、`.armedLocal` 首帧鼠标点击/滚轮 FIFO 修饰键中和，以及基于单次 UAC `schtasks /Create /XML`（兼容电池供电）的提权自启。
- **双向并行文件传输引擎**：基于 16 槽并发令牌表、多流公平调度与 `0x2A` 单任务暂停/继续/取消协议；接收端维护大小写折叠相对路径集合防子目录与同批撞名覆盖，落盘分别使用原生无覆盖原子重命名（Windows `::MoveFileExW(..., 0)` / macOS `renamex_np(..., RENAME_EXCL)`），并输出脱敏 `[XFER]` 生命周期日志。
- **Windows 异机分屏会话态 CCD 软断开**：双主机共享显示器且切至对端时，通过会话级 CCD 软断开逻辑隐藏本机不可见屏幕，不覆写系统持久化多屏配置数据库，支持三态重连探测与进程退出/异常自动恢复。

---

## 从源码构建、测试与发布

### 构建环境要求

| 目标产物 | 所需工具链 |
|---|---|
| macOS 应用 | Xcode 或 Command Line Tools（`swiftc`），零 Xcode 工程文件依赖 |
| 显示器端 APK | JDK 21 + Android SDK CLI（`platforms;android-34`、`build-tools;34.0.0`），无需 Gradle / Android Studio |
| Windows 应用 | Visual Studio 2022（C++ 桌面开发）+ Windows 11 SDK `10.0.22621`（打包安装包另需 PowerShell 7 + Inno Setup 6.3+） |

### macOS 构建与本地安装

```bash
./test.sh                        # 运行 macOS Core 单元测试
./build.sh                       # 编译通用二进制 build/MiDisplay.app 并自动选用稳定签名证书
./install.sh                     # 编译、优雅退出旧实例、免卸载原子覆盖安装至 /Applications 并启动
./scripts/package-pkg.sh         # 将 build/MiDisplay.app 打包为免卸载覆盖安装程序 .pkg
```

> **零成本（$0）免重授权签名说明**：
> - `build.sh` 会自动按优先级探测本机有效签名证书：`CODESIGN_IDENTITY` > `Developer ID Application` > `MiDisplay Dev` > 本机最新有效 `Apple Development` 证书（按 SHA-1 精确匹配，并对 `Apple Development` 写入锚定 `subject.OU` 的稳定 Designated Requirement，不含 `cdhash`）。
> - 若本机尚无代码签名证书，或希望创建一个 **10 年免续期** 的本地自签名证书，直接运行：
>   `./scripts/setup-signing.sh local-cert`
> - 若希望 **GitHub Releases 发布包** 同样免费获得跨版本保留 TCC 授权的稳定签名，运行：
>   `./scripts/setup-signing.sh export-ci`
>   按提示将本机免费 `Apple Development` 证书写入仓库 Secrets（`MACOS_SIGN_P12_BASE64`、`MACOS_SIGN_P12_PASSWORD`、`MACOS_SIGN_IDENTITY`）即可。

### 显示器端蓝牙 APK 构建与命令行部署

```bash
./android/build-apk.sh                       # 产出签名包 android/build/MiDisplayBLE.apk（包名保持 com.monitorswitch.ble）
./android/install-apk.sh <显示器IP> [Token]   # 可选：脱离 Mac 应用，直接通过命令行完成安装、授权、保活与随机 Token 配置
```

### Windows 构建与打包

```powershell
cd windows
.\build.ps1                 # 构建 Release x64（产物位于 windows\build\Release\）
.\package.ps1               # 生成安装程序、便携 ZIP 与 SHA-256 校验文件（产物位于 windows\dist\）
```

### 版本与双端混合自动发布

- 双端及 Android 伴侣服务版本号统一由 `VERSION.txt`、`windows/Version.h` 与 `windows/installer/MonitorSwitch.iss` 保持一致。
- 正式发版采用 **Mac 本地构建上传 + Windows/APK 云端自动构建** 混合工作流：在 `main` 分支运行 `./scripts/release-macos-local.sh --push-tag --wait-windows` 推送 `vX.Y.Z` 标签后，云端 `ubuntu-latest` 与 `windows-2022` 自动签名构建 APK 与 Windows 安装包/便携包，本机拉取同源签名 APK 并完成 macOS 通用架构构建、稳定签名（不含 `cdhash`）与 `.pkg`/`.zip` 上传，双端全量 8 项资产合流后自动清理旧版 GitHub Release（保留全部历史 Git Tag）。

---

## 目录结构

```text
macos/                     macOS 应用（SwiftUI，Core / App 分层）
  Sources/Core/            核心逻辑：Config / BleProtocol / BleClient / BleProvisioner / LanScanner / Adb / Device / TransportRouter / DisplayPower / InputHotkeyConfig / LaunchAtLogin / UpdateChecker / 步进与合并队列
  Sources/App/             界面与宿主：MonitorSwitchApp / AppState / OnboardingView / PanelContent / SettingsView / GlobalHotkeyManager / DisplayIdentifierOverlay / EventTap / HUD
  Tests/                   macOS Core 单元测试套件
android/                   显示器端蓝牙服务 APK（纯 Java，零第三方依赖，com.monitorswitch.ble）
  src/.../                 BleControlService / MonitorController / TvServiceBridge / KeepAliveAccessibilityService / BootReceiver / MainActivity
  build-apk.sh             纯 Android SDK CLI 构建脚本
  install-apk.sh           命令行 ADB 一键部署脚本
windows/                   Windows 托盘应用（C++/WinRT + WinUI 3，支持 BLE 与无线 ADB 双通道及多显示器）
  BleProtocol.h / BleClient.* / Adb.* / Device.* / Config.* / AppState.* / MainWindow.* / SettingsWindow.* / TrayHost.cpp
  tests/                   Windows 单测（含跨平台纯 C++20 BleAndConfigTests）
  build.ps1 / package.ps1  构建与 Inno Setup 打包脚本
Assets/                    公共内嵌组件（AppIcon.icns、MtkDirectTool.jar、VolDirectTool.jar 及源码）
docs/
  TECHNICAL.md             技术文档与技术支持（本文档）
  AGENT-SETUP.md           面向 AI 编程助手的自动化安装配置指南
build.sh / test.sh / install.sh
```

---

## 技术溯源与参考文献

> 本项目的底层硬件通信协议、寄存器直写链路及蓝牙/ADB 双通道基础工程框架，均由前辈开发者先行攻克并开源；**MiDisplay** 主要在此基础上进行了视觉美化、多屏与横竖屏交互打磨及开箱即用封装。以下以学术文献引用格式标注本文档各核心技术模块的原始出处：

- **`[1]` HanHan666666. *MonitorSwitch: Redmi G Pro 27U 控制工具 (`redmi-g-pro-27u-monitorswitch`)*. GitHub Repository, MIT License.**
  <https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch>
  - **对应本文档技术模块**：
    - `BleControlService` 蓝牙断网控制伴侣服务（`com.monitorswitch.ble`）、免系统配对弹窗的自定义 GATT Service UUID（`7E3A0001-9B4C-4F12-A8D5-6C1E2B3A4D00`）、应用层 `AUTH <token>` 鉴权、GATT Notify 状态推送及 ADB 一键部署链路；
    - `VolDirectTool` 系统级音量一步直写方案（经 `TvService` 拉起 `app_process` 并通过 `ActivityThread.systemMain()` 获取 `system` 上下文直调 `AudioManager.setStreamVolume`，绕过 `media_session` 假成功与 shell `AppOps` 限制）；
    - macOS SwiftUI 菜单栏 + Windows C++/WinRT & WinUI 3 托盘双端架构、BLE + 无线 ADB 双通道低延迟择优与故障转移框架，以及键盘媒体键接管与连按加速状态机。

- **`[2]` YiHoooong. *Mimonitor_Toolbox: Redmi G Pro 27U 显示器工具箱*. GitHub Repository, MIT License.**
  <https://github.com/YiHoooong/Mimonitor_Toolbox>
  - **对应本文档技术模块**（亦为文献 `[1]` 所引用的底层硬件逆向与控制基石）：
    - `MtkDirectTool.jar` 硬件寄存器直写工具与三步调光/控光生效机制（`g_disp__disp_back_light` / `g_video__vid_local_dimming` 寄存器直写 → `PIC_MODE_CHANGED` 画质管线刷新广播 → `settings` 记账）及 SDR / HDR 独立画面模式槽位映射；
    - 小米电视 `TvService`（`mitv.internal.ITvService`）非 Root 特权命令调用约定（`service call TvService 3` 与 `${IFS}` 空格编码）以及 `EXTSRC_PLAY` 外部输入源切换 Intent 与物理接口 ID（`HDMI1=23, HDMI2=24, DP=29, USB-C=30`）映射；
    - `AdbGuardian` 显示器端后台保活与待机唤醒机制（空壳 `AccessibilityService` 提权、`mitv.action.STR_BOOT_COMPLETED` 休眠唤醒广播监听、`persist.appcontrol_w_mask` 待机白名单掩码与 `AlarmManager` 兜底唤醒）。

- **`[3]` Google LLC. *Android SDK Platform-Tools (`adb`)*. Apache License 2.0.**
  <https://developer.android.com/tools/releases/platform-tools>
  - **对应本文档技术模块**：macOS 发布包内置的通用架构 `Contents/Resources/adb` 组件，负责局域网设备连接、首次蓝牙伴侣服务一键部署及无线 ADB 热备通道。
