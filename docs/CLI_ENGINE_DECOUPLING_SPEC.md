# MiDisplay 图形界面与服务引擎解耦及全量 CLI 总执行规格书

> **文档状态**：`FROZEN-EXECUTABLE-V1`（基于 `dev` 分支 `c2d4074` 实码核查 + `Gemini Carbon (High)` 对抗式架构审计定稿）  
> **适用范围**：macOS (`arm64` + `x86_64` Universal, macOS 13.0+) & Windows (`x64`, Windows 10 1809+ / Windows 11)  
> **强制上位规范**：[AGENTS.md](../AGENTS.md)、[DESIGN.md](../DESIGN.md)、[docs/RUST_CORE_SPEC.md](RUST_CORE_SPEC.md)、[docs/GPUI_RUST_CORE_INTEGRATION_SPEC.md](GPUI_RUST_CORE_INTEGRATION_SPEC.md)、[LICENSE](../LICENSE)（`MITNC-1.0`）

---

## 第 1 章：总体架构、进程拓扑与红线约束

### 1.1 目标对称三层拓扑

本方案将 MiDisplay 的 **服务引擎（Service Engine）** 与 **图形界面（GUI）** 在 macOS 与 Windows 双端对称解耦，保留现有双端原生硬件/OS 驱动（Swift / C++）与 `core-rs` 纯算法内核（后续按需渐进下沉），对外仍默认统一打包为一个 `MiDisplay` 安装包分发，同时支持纯无头后台运行与全功能终端操控。

```text
                    统一三层存储（均支持 MIDISPLAY_CONFIG_DIR 覆写）
   ┌────────────────────────────────────┬───────────────────────────────────────┐
   │ 声明式配置（dotfiles / Git 友好）    │ 运行态与受限密钥（隔离防误提交）        │
   │ macOS: ~/.config/midisplay/        │ macOS: ~/Library/Application Support/ │
   │   └── config.toml (toml_edit)      │        MiDisplay/                     │
   │ Win:   %APPDATA%\MiDisplay\        │ Win:   %LOCALAPPDATA%\MiDisplay\      │
   │   └── config.toml (toml_edit)      │   ├── state.json (拓扑/缓存/WAL)       │
   │                                    │   └── secrets.json (0600 / DPAPI+ACL)  │
   └─────────────────▲──────────────────┴──────────────────▲────────────────────┘
                     │ 引擎单写者原子落盘 + 父目录防抖热重载  │
 ┌───────────────────┴─────────────────────────────────────┴────────────────────┐
 │                     常驻无头服务引擎 (Service Engine)                          │
 │  • macOS: MiDisplay.app/Contents/MacOS/MiDisplay (com.midisplay.app,         │
 │           LSUIElement=true, NSApplication 无窗事件循环, 保 6 项 TCC 0 重授权,  │
 │           仅链接 libmidisplay_core.a，移除 ui-gpui/mac-bundle 与 Metal)       │
 │  • Windows: {app}\midisplayd.exe (SUBSYSTEM:WINDOWS, <15 MiB 闲置红线,        │
 │             --daemon 无托盘; 桌面模式按需保留轻量 Win32 托盘;                  │
 │             Named Pipe ⇄ MiDisplayInputService.exe [仅信任 midisplayd.exe])   │
 │  • 视觉边界: 0 交互窗口、0 GPUI/Metal/D3D11、0 Dock；仅按需懒加载 3 个被动     │
 │             点击穿透硬件/钩子浮层 (AlphaDimming/CursorPortal/Calibration)     │
 │  • 核心所有权: 硬件驱动 (BLE/ADB/DDC/Audio/KVM/Clipboard/Peer/Updater) +      │
 │               剪贴板历史(10)/传输归档(20)/缩略图元数据 + core-rs FFI          │
 └──────────▲─────────────────────────────────────────────────▲─────────────────┘
            │ 主控制面通道 (JSON-RPC 2.0 NDJSON)               │ 受限 Agent 通道
            │ macOS: UDS engine.sock (0600, LOCAL_PEERCRED)   │ macOS: engine-agent.sock
            │ Win:   \\.\pipe\MiDisplayEngine_<SID> (SID ACL) │ Win:   MiDisplayAgent_<SID>
            │                                                 │ [服务端无条件强制 AiAgent]
     ┌──────┴──────────────────────┐                          ▼
     ▼                             ▼                 ┌──────────────────────┐
┌──────────────────────┐  ┌────────────────────────┐ │ 沙箱 Agent / 未来 MCP │
│ CLI 客户端 midisplay  │  │ 可选 GUI 客户端 (GPUI)  │ │ midisplay-mcp        │
│ • 纯 Rust 控制台程序  │  │ • macOS: Contents/     │ │ (直连 Agent 专用通道, │
│   (~2-4 MB, <10ms 启) │  │   Helpers/MiDisplayUI  │ │  强制受 AgentGate 与  │
│ • macOS: /usr/local/ │  │   .app (+gallery dylib)│ │  BLAKE3 审计链管控)   │
│   bin/midisplay 软链  │  │ • Win: MiDisplayUI.exe │ └──────────────────────┘
│ • Win: {app}\        │  │ • 内置 Rust JSON-RPC   │
│   midisplay.exe(PATH)│  │   客户端 + live 适配层  │
│ • 16 领域 100% 覆盖   │  │ • 零 core-rs 链接      │
└──────────────────────┘  └────────────────────────┘
```

### 1.2 双端二进制与目录布局规范

#### 1.2.1 macOS Bundle 结构（`/Applications/MiDisplay.app`）

```text
MiDisplay.app/
└── Contents/
    ├── Info.plist                              # CFBundleIdentifier=com.midisplay.app, LSUIElement=true,
    │                                           # CFBundleExecutable=MiDisplay, midisplay:// URL scheme
    ├── MacOS/
    │   ├── MiDisplay                           # 通用二进制 (arm64+x86_64)：无头服务引擎，仅链接 libmidisplay_core.a
    │   └── midisplay-cli                       # 通用二进制 (arm64+x86_64)：纯 Rust CLI 客户端（规避 APFS 大小写不敏感与 MiDisplay 冲突；软链为 midisplay）
    ├── Helpers/
    │   └── MiDisplayUI.app/                    # 独立 GPUI 图形界面包（独立 Bundle ID: com.midisplay.ui）
    │       └── Contents/
    │           ├── Info.plist                  # CFBundleIdentifier=com.midisplay.ui, LSUIElement=true(可动态切 .regular)
    │           ├── MacOS/MiDisplayUI           # 通用二进制：薄 Swift 宿主壳 + libmidisplay_gpui.a（零 core-rs 符号）
    │           └── Frameworks/
    │               └── libMiDisplayGallery.dylib   # 匹配 ui-gpui/src/gallery.rs:88-96 的 ../../Frameworks/ 相对加载路径
    └── Resources/
        ├── AppIcon.icns
        ├── adb                                 # 通用二进制 (arm64+x86_64)，独立签名
        ├── MiDisplayBLE.apk
        ├── MtkDirectTool.jar
        ├── VolDirectTool.jar
        ├── HpdDirectTool.jar
        ├── LICENSE
        └── THIRD_PARTY_LICENSES.md
```

- **CLI `PATH` 软链策略**：
  - `.pkg` 安装包 `postinstall`（以 `root` 执行）：确保 `/usr/local/bin` 目录存在并创建/更新软链 `/usr/local/bin/midisplay -> /Applications/MiDisplay.app/Contents/MacOS/midisplay-cli`。
  - 无特权环境（`./install.sh` 或用户手动运行 `midisplay daemon install-cli`）：按优先级尝试写入软链：
    1. `/usr/local/bin/midisplay`（若可写）；
    2. `/opt/homebrew/bin/midisplay`（若目录存在、可写且位于 `PATH`）；
    3. `~/.local/bin/midisplay`（自动创建目录并打印 `PATH` 提示）。
  - 因为安装的是指向 `.app` 内部二进制的软链，应用内免提权自动更新替换 `MiDisplay.app` 后，`midisplay` CLI 自动同步升级，无需再次提权。
- **macOS 5 步自内向外分层签名规范**（严格遵守 `AGENTS.md` §1，严禁对主包使用 `--deep` 叠加 `-r`）：
  1. 独立签名 `Contents/Helpers/MiDisplayUI.app/Contents/Frameworks/libMiDisplayGallery.dylib`；
  2. 独立签名 `Contents/Helpers/MiDisplayUI.app`（使用其独立 Bundle ID `com.midisplay.ui` 写入锚定 `subject.OU` 的 DR，不含 `cdhash`）；
  3. 独立签名 `Contents/Resources/adb`；
  4. 独立签名 `Contents/MacOS/midisplay-cli`；
  5. 最后签名外层 `MiDisplay.app`（保留 `identifier "com.midisplay.app"` 与锚定 `subject.OU` 的 DR，不含 `cdhash`）。
  - 签名后必须验证：`codesign --verify --deep --strict build/MiDisplay.app`、`codesign -dr - build/MiDisplay.app` 无 `cdhash`，且对 `MiDisplay`、`midisplay-cli`、`MiDisplayUI` 三个 Mach-O 均验证 `lipo -archs` 包含 `arm64` 与 `x86_64`。

#### 1.2.2 Windows 目录布局（`{localappdata}\Programs\MiDisplay`）

```text
{app}\
├── midisplayd.exe                  # 原 MiDisplay.exe 重命名：无头服务引擎 (SUBSYSTEM:WINDOWS, 链接 midisplay_core.lib)
├── midisplay.exe                   # 纯 Rust 控制台 CLI (SUBSYSTEM:CONSOLE, 零 core-rs / GPUI 链接)
├── MiDisplayUI.exe                 # 独立 GPUI 图形客户端 (SUBSYSTEM:WINDOWS, 链接 midisplay_gpui.lib + gpui.lib)
├── MiDisplayInputService.exe       # LOCAL SYSTEM 服务安装包体（零 Rust 依赖，严格仅信任 midisplayd.exe）
├── tools\                          # 隔离内置工具，防止 {app} 进入用户 PATH 时遮蔽用户系统 Android SDK adb
│   ├── adb.exe
│   ├── AdbWinApi.dll
│   ├── AdbWinUsbApi.dll
│   ├── MtkDirectTool.jar
│   ├── VolDirectTool.jar
│   └── HpdDirectTool.jar
├── msvcp140.dll / vcruntime140.dll / vcruntime140_1.dll   # App-local MSVC /MD CRT
├── NotoSansSC-OFL.txt
├── LICENSE
├── THIRD_PARTY_LICENSES.md
└── README-Windows.md
```

- **Windows 重命名与安全收口清单**：
  1. **防大小写冒充漏洞**：`windows/InputServiceProtocol.h`（`NormalizeTrustedClientPath`）、`windows/service/ServiceMain.cpp`、`windows/service/InputHelperRuntime.cpp`、`windows/InputServiceClient.cpp` 全部将受信任客户端文件名硬校验收口为 **`midisplayd.exe`**，彻底杜绝控制台 CLI `midisplay.exe` 因 NTFS 大小写不敏感冒充受信任客户端连接 `LOCAL SYSTEM` 输入服务。（鉴于 UAC 输入服务尚未面向外部正式发布，直接干净切换，开发机在 Phase 3 重装一次服务即可。）
  2. **防旧版 `adb.exe` 残留遮蔽 `PATH`**：`MonitorSwitch.iss` 在 `PrepareToInstall` 执行 `adb.exe kill-server`（兼容检测 `{app}\tools\adb.exe` 与旧 `{app}\adb.exe`）后，必须在 `[InstallDelete]` 中显式删除根目录旧残留：`{app}\adb.exe`、`{app}\AdbWinApi.dll`、`{app}\AdbWinUsbApi.dll`、`{app}\MtkDirectTool.jar`、`{app}\VolDirectTool.jar`、`{app}\HpdDirectTool.jar`、`{app}\MiDisplay.exe`。
  3. **资产路径适配**：更新 `windows/Adb.cpp`、`windows/Util.h`（`FindAsset`）、`windows/Device.cpp`、`windows/package.ps1` 及 `.github/workflows/release-windows.yml`，统一从 `{app}\tools\` 查找内置 `adb.exe` 与 `.jar`。
  4. **用户 `PATH` 与自启迁移**：`MonitorSwitch.iss` 启用 `ChangesEnvironment=yes`，以无特权方式将 `{app}` 幂等追加至 `HKCU\Environment\Path`（卸载时幂等移除），并将开始菜单/桌面快捷方式、`HKCU\Software\Microsoft\Windows\CurrentVersion\Run\MiDisplay`、`windows/Startup.cpp` 与防火墙规则全部迁移指向 `{app}\midisplayd.exe`。

### 1.3 务实无头边界与组件归属矩阵

为兼顾 HDR/EDR 亮度安全、125–1000Hz 底层输入钩子同步命中、1.5 万行已验证点击穿透原生代码稳定性以及 Windows `<15 MiB` 桌面常驻内存红线，各视觉/交互组件明确划分如下：

| 组件 / 能力 | 归属进程 | 闲置行为与内存影响 | 纯无头（`--daemon` / 无 GUI）行为 |
| :--- | :--- | :--- | :--- |
| 控制中心（Control Center）、快捷面板（Quick Panel）、通知横幅（Banner）、常规亮度/音量 GPUI HUD、交互式弹窗/文件选择/内联重命名、传输进度胶囊 | **`MiDisplayUI`**（可选） | 未启动时 **0 进程、0 GPU 内存**；关闭窗口后可退回托盘或完全退出进程 | 不渲染；CLI 显式请求打开界面或强视觉 UI 操作时返回 `GUI_NOT_CONNECTED`（传 `--launch-ui` 可按需拉起） |
| macOS 菜单栏图标（`NSStatusItem`）与右键菜单 | **`MiDisplayUI.app`** | 随 GUI 启动呈现；退出 GUI 后消失 | 无菜单栏图标，引擎后台静默运行 |
| Windows 系统托盘图标（`TrayIcon` Win32 `Shell_NotifyIconW`） | **`midisplayd.exe`**（桌面模式按需启用） | 纯 Win32 零 D3D11，**稳守常规桌面 `<15 MiB` 红线**；点击图标按需拉起/唤醒 `MiDisplayUI.exe` | `--daemon` 模式下**不创建托盘图标**，纯后台运行 |
| **3 个被动点击穿透硬件/钩子浮层**：`AlphaDimmingOverlay`（HDR/EDR Tier 4 亮度与软息屏兜底）、`CursorPortalOverlay`（125–1000Hz 跨屏光效/拖拽徽章）、`ScreenCalibrationOverlay`（光学标定尺 + 底层钩子微秒级同步命中 `Done` 胶囊） | **引擎原生驱动层（懒加载）** | 未使用时 **0 窗口、0 GPU/D2D DLL 加载**（已通过 `TrayMemory.ps1` `<15 MiB` 与零 `d3d11.dll` 门禁） | 在 HDR 软息屏、物理亮度键调亮、KVM 跨屏和双机标定触发时仍保证安全与精度，退出 `MiDisplayUI` 绝不导致 HDR 屏幕爆亮 |
| 单屏/多屏识别编号（`DisplayIdentifierOverlay` / `VolumeHud` Identify） | **引擎懒加载原生无焦点浮层**（或由已连 GUI 协同） | 未触发时 0 窗口；触发后自动定时销毁 | `midisplay display identify` 在无 GUI 时亦可直接点亮物理屏编号；若无活动图形桌面会话（如纯 SSH 无登录用户）则返回 `NO_GUI_SESSION` |
| 剪贴板历史（10 条）、传输完成归档（20 条）、4 KiB 缩略图元数据 | **服务引擎** | 常驻内存极小，跨 GUI 启停不丢失 | 无头期间持续记录，CLI `clipboard history` / `transfer list` 及重连后的 GUI 实时可见 |

### 1.4 不可违背的工程红线

1. **macOS 红线**：免费稳定签名（`$0`），`codesign --verify --deep --strict` 全绿且主包 DR 严禁出现 `cdhash`；纯 `swiftc` 无 Xcode 工程编译 `arm64 + x86_64` 通用二进制；保持 `AGENTS.md` §4 本地 Mac + 云端 Windows/APK 混合发布模式，**严禁恢复 `.github/workflows/macos-ci.yml` 与 `release.yml` 自动触发**。
2. **Windows 红线**：全链路 MSVC **`/MD`** 动态 CRT；`MiDisplayInputService.exe` **零 Rust 链接**；严禁拼接 `cmd.exe /c`、`netsh.exe`、`schtasks.exe` 或释放裸临时脚本（防 Defender 启发式误报）；`midisplayd.exe` 闲置私有工作集严格 **`< 15 MiB`** 且零加载 `d3d11.dll`。
3. **GPUI 体验红线（`AGENTS.md` §3.1）**：以 `f1f1807` 为基准，窗口连续调窗流畅、自适应布局不整页缩放、Liquid Glass 与混合新拟态双主题浅深四态完整保留；Phase 2/3 须在 macOS 与 Windows 实机跑通 `glass_check`（`MIDISPLAY_TONE_CHECK=1` 与 4 态 `MIDISPLAY_RESIZE_CHECK`）及双端回归记录。
4. **Rust 工具链红线**：`core-rs` 保持 `edition = "2021"`、`rust-version = "1.81"`、严禁引入 `tokio` / `async-std` / `openssl` / `ring`（受 `dag_guard.rs` 硬守卫）。

---

## 第 2 章：三层配置存储、完整 TOML Schema 与零损迁移规范

### 2.1 分目录三层存储布局与测试隔离

| 层级 | 文件名 | 语义与可编辑性 | macOS 默认路径 | Windows 默认路径 |
| :--- | :--- | :--- | :--- | :--- |
| **L1 声明式配置** | `config.toml` | 人类可编辑、支持注释、可纳入 Git/dotfiles、支持 CLI 读写与外部手改热重载 | `${XDG_CONFIG_HOME:-~/.config}/midisplay/config.toml` | `%APPDATA%\MiDisplay\config.toml` |
| **L2 动态运行态** | `state.json` | 机器高频写盘状态：毫米拓扑记忆、模式托管、时钟偏置、设备缓存、崩溃恢复 WAL | `~/Library/Application Support/MiDisplay/state.json` | `%LOCALAPPDATA%\MiDisplay\state.json` |
| **L3 受限密钥** | `secrets.json` | BLE 鉴权 Token、本机 Peer Ed25519/X25519 私钥、信任对端公钥指纹 | `~/Library/Application Support/MiDisplay/secrets.json` | `%LOCALAPPDATA%\MiDisplay\secrets.json` |
| **运行态 IPC / 锁 / 审计** | `engine.sock` / `engine-agent.sock` / `instance.lock` / `audit/` | 本地套接字、单实例锁、Keyed-BLAKE3 `agent_audit.jsonl` | `~/Library/Application Support/MiDisplay/` | `%LOCALAPPDATA%\MiDisplay\`（Pipe 在 `\\.\pipe\`） |

#### `MIDISPLAY_CONFIG_DIR` 覆写与隔离规则（防 `SUN_LEN` 溢出与 E2E 冲突）

当环境变量 `MIDISPLAY_CONFIG_DIR`（或 CLI `--config-dir <dir>`）非空时：
1. 三层文件统一定位至 `<dir>/config.toml`、`<dir>/state.json`、`<dir>/secrets.json`、`<dir>/audit/`。
2. 基于规范化目录路径计算短哈希 `hash8 = hex(blake3(canonical_dir)[0..4])`（8 位小写十六进制）：
   - **macOS UDS 路径**：放在 `/tmp/midisplay-<uid>/<hash8>.sock` 与 `/tmp/midisplay-<uid>/<hash8>-agent.sock`（目录权限 `0700`、socket `0600`），总长度恒约 `36–42` 字节，彻底规避 macOS `sockaddr_un.sun_path` 的 **104 字节上限**（解决 `$TMPDIR` 长路径崩溃问题）。常规默认模式下若 `~/Library/Application Support/MiDisplay/engine.sock` 超过 96 字节，亦自动回退至 `/tmp/midisplay-<uid>/default.sock` 并在 `state.json` 记录实际路径。
   - **Windows 命名管道与互斥量**：`\\.\pipe\MiDisplayEngine_<SID>_<hash8>`、`\\.\pipe\MiDisplayAgent_<SID>_<hash8>`、互斥量 `Local\MiDisplay.Engine.<hash8>`，确保 E2E 并行测试绝不与开发机常驻实例冲突。
3. 引擎启动支持 `--no-lan-bind`（跳过 UDP `49527`/TCP `49528-49529`/UDP `49530` 监听），供隔离无头 E2E 测试并发运行。

### 2.2 完整 `config.toml` Schema（`schema_version = 1`）

```toml
# MiDisplay 统一声明式配置文件 (Schema v1)
# 修改并保存后引擎将在 300ms 防抖后自动热重载；若存在语法或校验错误，引擎拒绝加载且绝不覆盖此文件。
schema_version = 1

[daemon]
# 开机自启开关（同步 macOS SMAppService.mainApp / Windows HKCU Run）
launch_at_login = false
# 开机自启运行模式: "engine_and_tray"（默认：引擎 + 托盘/轻量常驻） | "headless"（纯无头引擎）
startup_mode = "engine_and_tray"
# 诊断调试日志（开启后追加记录 DEBUG 级别）
debug_logging = false

[ui]
# macOS 专属：是否在 Dock 显示 MiDisplayUI 图标
show_dock_icon = false
# 主题模式: "glass"（Liquid Glass） | "soft"（混合新拟态）
theme = "glass"
# 外观色彩: "system" | "light" | "dark"
appearance = "system"
# 混合新拟态浮雕深度 (0..100)
emboss_depth = 50
# 常规亮度/音量屏幕 HUD 浮层
show_hud = true
# 显示器原生绿色音量 OSD
show_monitor_volume_osd = false
# 通知开关
notify_files = true
notify_devices = true
# 快捷面板模块可见性
[ui.panel]
show_display_card = true
show_picture_controls = true
show_display_power = true
show_topology_rebuild = true
show_audio_mixer = true

[displays]
# 当前选中显示器（智能显示器 profile UUID 或外部显示器稳定键）
selected_id = ""
# 快捷面板与命令默认多屏同步切源
sync_input_switch = false
# 异机分屏自动软断开拓扑开关
off_host_auto_disconnect = true
# 手动覆盖的显示器物理对角线英寸（key = 稳定显示器 ID，value = 5.0..200.0）
[displays.manual_diagonal_inches]
# "edid:1234:5678:ABCD" = 27.0

# 仅本机自定义别名（key = 稳定显示器 ID 或 "topology:<stable_key>"，1..16 字符）
[displays.aliases]
# "edid:1234:5678:ABCD" = "主屏"

# 端口到主机的手动映射覆盖（key = 稳定显示器 ID，子表 key = 端口码字符串，value = "mac" | "win" | "auto"）
[displays.port_host_overrides]
# "edid:1234:5678:ABCD" = { "29" = "mac", "23" = "win" }

# 智能显示器配置列表（BLE Token 严禁存放在此处，通过 secrets_ref 关联 secrets.json）
[[displays.smart_monitors]]
id = "550e8400-e29b-41d4-a716-446655440000"
name = ""                             # 留空回退系统识别名
linked_display_id = ""                # 跨平台稳定物理屏幕 ID（macOS DisplayUUID / Win monitorDevicePath）
manual_display_override = false       # true 时禁止方向自愈自动撤销绑定
[displays.smart_monitors.adb]
enabled = false
address = ""                          # 规范化 IP:port（裸 IP 自动补 :5555）
[displays.smart_monitors.ble]
enabled = false
device_id = ""                        # 8 位大写十六进制短 ID（如 "A3F91C02"）
peripheral_id = ""                    # macOS peripheralUUID / Win BLE 地址

# 非智能外接显示器（DDC/CI 与软件调光偏好）
[[displays.external]]
stable_id = ""                        # EDID/DisplayUUID/monitorDevicePath 稳定键
edid_hardware_id = ""
# 调光后端: "auto" (DDC->Gamma->Alpha) | "gamma" | "alpha"
brightness_backend = "auto"
# 自定义/学习到的 DDC 输入源列表
# ports = [{ opcode = 96, code = 15, label = "DP" }]
ports = []

[layout]
# 异构 PPI 局部接缝畸变补偿
local_seam_warp = true

[peer]
# 局域网发现授权标记（macOS 首次触发局域网发现后置 true）
lan_discovery_authorized = false

[kvm]
# 对称跨屏键鼠共享常驻开关（v2 默认 true）
enabled = true
# 切源自动跟随焦点
switch_focus_follow = false
# 跨屏切换快捷键（规范键位描述，如 "Ctrl+Cmd+K" / "Ctrl+Alt+K"）
toggle_hotkey = "Ctrl+Cmd+K"
# 按 "<local_host_id>.<peer_host_id>" 隔离的跨屏鼠标速度倍率 (0.25..2.00)
[kvm.cross_mouse_speed]
# "A1B2C3D4.E5F60718" = 1.0

[clipboard]
# 剪贴板与跨机文件粘贴同步开关
enabled = true
# 跨机文件默认接收目录（留空使用系统 Downloads/MiDisplay）
default_paste_directory = ""

[audio]
# 键盘音量键拦截
capture_volume_keys = true
# 音量键路由策略: "follow_active_output" | "always_cursor_monitor"
volume_routing_mode = "follow_active_output"
# 音量键目标: "cursor" | "selected" | "monitor:<id>"
volume_key_target = "cursor"
# 外放自动 WebRTC AEC3 回声消除
auto_speaker_aec = true
# 音频路由视图模式: "tape" | "matrix" | "dial"
router_view_mode = "tape"
router_expanded = false
mic_expanded = true
expanded_column = "mic"               # "" | "mic" | "hosts" | "outputs"
focused_output_id = ""                # 音频端点 global_id
# 端点自定义声学延迟补偿（毫秒，key = 端点 global_id）
[audio.endpoint_acoustic_offsets_ms]
# "local:BuiltInSpeaker" = 0.0

[hotkeys]
# 键盘亮度键拦截
capture_brightness_keys = true
# 亮度键目标: "cursor" | "selected" | "all" (Win) | "monitor:<id>"
brightness_key_target = "cursor"
# Windows 自定义亮度快捷键（可选，规范组合键字符串）
brightness_up = ""
brightness_down = ""
# 全局切源快捷键目标: "cursor" | "selected" | "all" | "monitor:<id>"
input_switch_target = "cursor"
# 各输入源快捷键（key = "dp" | "hdmi1" | "hdmi2" | "usbc"）
[hotkeys.inputs]
dp = ""
hdmi1 = ""
hdmi2 = ""
usbc = ""

[engine_overrides]
# Rust Core Phase 3.5 运行时灰度开关（环境变量优先级高于本节）
audio_opus_fallback = true
kvm_v3 = true
transfer_v3 = true
```

### 2.3 `state.json` 与 `secrets.json` 规范与写盘安全

#### `state.json`（引擎独占运行态持久化）
存放高频变化、机器学习/自愈或崩溃恢复数据，**绝不写入 `config.toml`** 以杜绝写放大与热重载抖动：
- `schema_version`: `1`
- `host_id`: 8 位大写十六进制本机持久主机 ID（用于多主机端口租约与 Peer 身份）
- `has_launched_before` / `onboarding_completed` / `first_run_system_auth_prompted`
- `last_known_local_ports`: `{ "<smart_monitor_id>": 29 }`
- `peer_runtime`: `{ "paired_peer_host_id", "paired_peer_name", "paired_peer_os", "last_ip", "last_clock_bias_ms", "trusted_peer_slots": [...] }`
- `workspace`: 迁移自 `display_workspace.json`（`unified_layout` 毫米坐标、`remembered_display_origins` 含 Layer 2 模式托管、`physical_topology` 合并组与连线图）
- `recovery_wal`: `{ "soft_disabled_displays": [...], "gamma_backup": [...], "audio_mute_recovery": ..., "audio_session_mute_recovery": ..., "audio_default_render_recovery_uid": ... }`
- `ipc_endpoint`: 运行中实际绑定的 UDS 路径 / Named Pipe 名称（供长路径回退时 CLI 自动发现）
- `migration`: `{ "migrated_at_utc", "source": "macos_defaults" | "windows_registry", "legacy_preserved": true }`

#### `secrets.json`（受限密钥存储）
```json
{
  "schema_version": 1,
  "peer_identity": {
    "host_id": "A1B2C3D4",
    "ed25519_private_key_hex": "...",
    "x25519_private_key_hex": "...",
    "paired_peer_public_keys": {}
  },
  "ble_tokens": {
    "550e8400-e29b-41d4-a716-446655440000": "..."
  }
}
```
- **Unix (macOS) 零 TOCTOU 原子写盘**：先创建同目录临时文件 `secrets.json.tmp.<pid>.<rand>` 时直接传入 `O_CREAT | O_EXCL | O_WRONLY` 与权限 `0o600`（对齐 `core-rs/crates/midisplay-runtime/src/agent_gate.rs:384-393`），`write_all` + `sync_all` 后原子 `rename` 覆盖目标，杜绝任何 `0644` 暴露窗口。
- **Windows DPAPI + 受保护 DACL 双重加固**：
  1. 将 JSON 明文字节经 `CryptProtectData(..., CRYPTPROTECT_UI_FORBIDDEN)` 加密为当前 Windows 用户绑定的二进制密文并 Base64 封装（`{"schema_version": 1, "encoding": "dpapi-v1", "ciphertext_b64": "..."}`）；
  2. 创建临时文件时通过 `CreateFileW` 传入显式 `SECURITY_ATTRIBUTES` 受保护 DACL（`D:P(A;;FA;;;<CurrentUserSID>)(A;;FA;;;SY)`，禁用父目录权限继承），`FlushFileBuffers` 后以 `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING)` 原子替换。

### 2.4 单写者原子落盘、`toml_edit` 与防抖热重载状态机

1. **在线单写者原则**：引擎运行期间，CLI 与 GUI 的全部配置修改均经由引擎 JSON-RPC 执行，由引擎统一串行写盘；引擎未运行时，CLI 仅允许对 `config.toml` 执行离线 `config get/set/validate/export/import`（写盘前获取同目录 advisory 文件锁 `config.lock`）。
2. **保留注释与键序**：通过 `toml_edit::DocumentMut` 就地更新叶子节点，保留用户手工注释、空行与表顺序；写盘采用 `300ms` 尾缘合并防抖（高频滑块/批量命令合并为一次落盘）+ 同目录临时文件 `fsync` + 原子 `rename`。
3. **父目录监听与防自触发热重载**：
   - 文件监听器监听 `config.toml` **所在父目录**（因为原子 `rename` 会更换 inode，直接监听文件 fd 会在第一次保存后失效）。
   - 引擎每次自己完成原子写盘后，记录 `(inode_or_file_id, blake3_hash)`；收到文件变更事件后防抖 `250ms` 读取文件内容，若 `(inode_or_file_id, blake3_hash)` 匹配自身最后一次写入则直接静默丢弃（零自触发循环）。
   - 若外部手改内容为合法 TOML 且通过 Schema 校验：按节计算 diff，增量应用到运行时服务并广播 `config.reloaded` 事件（`source: "file_watch"`）。
   - 若外部手改存在 TOML 语法或字段校验错误：**引擎保持当前内存配置不变，绝不覆盖用户手改文件**，记录错误日志并广播 `config.reload_failed` 事件（附带行号与错误详情，供 `midisplay config validate` 与 GUI 提示）。

### 2.5 双端旧配置全量迁移映射表与回滚保障

首次启动检测到 `config.toml` 不存在且存在旧存储时，引擎一次性执行幂等迁移，完成后写入 `state.json.migration` 标记，**旧 macOS `UserDefaults` / `peer_identity.json` / `display_workspace.json` 与 Windows 注册表 `HKCU\Software\Wuhan\MiDisplay` 均保持只读不删除**，确保用户降级回旧版本时配置 100% 完好；同时提供 `midisplay config migrate --check | --from-legacy [--force]` 显式诊断与重迁。

| macOS 旧存储键（`UserDefaults com.midisplay.app` / `App Support`） | Windows 旧存储键（`HKCU\Software\Wuhan\MiDisplay`） | 新三层目标路径 |
| :--- | :--- | :--- |
| `MonitorSwitch.monitors.v2`（不含 `ble.token`） | `Monitors` / 旧 `DeviceAddress`（不含 `bleToken`） | `config.toml` → `[[displays.smart_monitors]]` |
| `MonitorSwitch.monitors.v2[*].bluetooth.token` | `Monitors[*].bleToken` | `secrets.json` → `ble_tokens.<id>` |
| `MonitorSwitch.selectedMonitorId` | `SelectedMonitorId` | `config.toml` → `displays.selected_id` |
| `MiDisplay.hostId` / `peer_identity.json:hostId` | `HostId` / `PeerLinkJson.hostId` | `state.json` → `host_id` & `secrets.json` |
| `peer_identity.json`（私钥、已配对密钥） | `PeerLinkJson`（私钥与对端密钥） | `secrets.json` → `peer_identity` |
| `peer_identity.json`（对端主机元信息、`lastClockBiasMs`） + `MiDisplay.trustedPeerSlots.v1` | `PeerLinkJson`（对端元信息） + `TrustedPeerSlots` | `state.json` → `peer_runtime` |
| `display_workspace.json`（`unifiedLayout`、`rememberedDisplayOrigins`、`physicalTopology`） | `PeerLinkJson`（`unifiedLayout`、`rememberedOrigins`、`physicalTopology`） | `state.json` → `workspace` |
| `display_workspace.json:manualDiagonalInches` | `ManualDiagonalInchesMap` | `config.toml` → `displays.manual_diagonal_inches` |
| `MiDisplay.ddcDisplaySettings.v1` | `ExternalDisplaysJson` + `ForceAlphaOverlayKeys` | `config.toml` → `[[displays.external]]` |
| `g3-display-aliases` | `DisplayAliasesJson` | `config.toml` → `displays.aliases` |
| `g4-display-maps` | `PortHostOverridesJson` | `config.toml` → `displays.port_host_overrides` |
| `MiDisplay.offHostAutoDisconnect.enabled` | `OffHostAutoDisconnectEnabled` | `config.toml` → `displays.off_host_auto_disconnect` |
| `MonitorSwitch.syncInputSwitchInPanel` | `SyncInputSwitch` | `config.toml` → `displays.sync_input_switch` |
| `MiDisplay.localSeamWarpEnabled.v1` | `LocalSeamWarpEnabled` | `config.toml` → `layout.local_seam_warp` |
| `peerLink.lanDiscoveryAuthorizedByUser` | *(N/A)* | `config.toml` → `peer.lan_discovery_authorized` |
| `MiDisplay.synergy.softKvmEnabled` / `ToggleHotkey` / `SwitchFocusFollow` / `crossMouseSpeed.*` | `SoftKvmJson` | `config.toml` → `[kvm]` & `[kvm.cross_mouse_speed]` |
| `MiDisplay.synergy.clipboardSyncEnabled` / `defaultPasteDirectory` | `ClipboardSyncEnabled` / `DefaultPasteDirectory` | `config.toml` → `[clipboard]` |
| `MonitorSwitch.captureVolumeKeys` / `volumeKeyTarget` + `MiDisplay.audioVolumeRoutingMode.v1` / `autoSpeakerAec` / `audioRouter.*` / `audioMixer.expandedCol` / `userOffsetMs.*` / `com.midisplay.audio.userAcousticOffsetMs.*` | `CaptureVolumeKeys` / `HotkeysJson.volumeTarget` / `AudioVolumeRoutingMode` / `AutoSpeakerAec` / `AudioRouter*` / `AudioMicExpanded` / `AudioExpandedColumn` / `AudioFocusedOutputId` / `AudioEndpointAcousticOffsets` | `config.toml` → `[audio]` & `[audio.endpoint_acoustic_offsets_ms]` |
| `MonitorSwitch.captureBrightnessKeys` / `brightnessKeyTarget` / `inputHotkeys.v1` / `inputHotkeyTarget.v1` | `GpuiBrightnessKeysEnabled` / `HotkeysJson`（含自定义亮度热键） | `config.toml` → `[hotkeys]` & `[hotkeys.inputs]` |
| `appearance-v1` + `MonitorSwitch.showDockIcon` + `MiDisplay.showScreenHudOverlay` / `gpui.hud` / `gpui.files` / `gpui.devices` / `showMonitorVolumeOsd` / `panel.show*` / `showAudioMixerInPanel` | `GpuiPreferences` + `GpuiHudEnabled` / `GpuiFilesNoticeEnabled` / `GpuiDevicesNoticeEnabled` / `ShowMonitorVolumeOsd` / `ShowPictureControlsInPanel` / `ShowDisplayCardInPanel` / `ShowAudioMixerInPanel` | `config.toml` → `[ui]` & `[ui.panel]` |
| `MiDisplay.diagnostics.debugLoggingEnabled` + `SMAppService.mainApp` | `DebugLogging` + `HKCU\...\Run\MiDisplay` | `config.toml` → `[daemon]` |
| `AudioOpusFallbackEnabled` / `kvmEngineV3Enabled` / `transferEngineV3Enabled` | `KvmEngineV3Enabled` | `config.toml` → `[engine_overrides]` |
| 崩溃恢复 WAL、`MiDisplay.hasLaunchedBefore`、`onboardingCompleted` | `AudioMuteRecovery` / `AudioSessionMuteRecovery` / `AudioDefaultRenderRecoveryUid` / `FirstRunSystemAuthPrompted` | `state.json` → `recovery_wal` & 标志位 |

---

## 第 3 章：统一资源寻址与双通道 JSON-RPC 2.0 本地 IPC 协议

### 3.1 持久稳定 ID 规范与 CLI 选择器解析算法

彻底淘汰旧 GPUI `version = 1` 的会话临时 `u32` 句柄作为外部 API 标识。所有配置与 JSON-RPC 2.0 请求/响应一律采用**持久稳定字符串 ID**：

| 资源类型 | 规范稳定 ID 格式示例 | 说明 |
| :--- | :--- | :--- |
| 系统显示器（OS Display） | `disp:<platform_stable_key>`（如 `disp:uuid:37D8832A-...` / `disp:edid:GSM-5B09-...`） | macOS 锚定 CoreGraphics DisplayUUID，Windows 锚定 `monitorDevicePath`/EDID |
| 智能显示器配置（Smart Profile） | `smart:<uuid>` | 与 `config.toml` `[[displays.smart_monitors]].id` 一致 |
| 物理拓扑合并显示器（Topology Monitor） | `topo:grp:<group_id>` 或 `topo:ep:<host_id>:<stable_key>` | 跨机共享物理屏稳定标识 |
| 物理拓扑端口（Topology Port） | `port:<topo_monitor_id>:<port_id>` | 稳定端口节点 ID |
| 对等主机（Peer / Host） | `host:<8hex>`（如 `host:A1B2C3D4`） | 持久 8 位大写十六进制主机 ID |
| 音频输出/麦克风端点 | `audio:<global_id>` | 复用 `AudioMixerCoordinator` / `AudioMixerEngine` 的跨机 `globalId` |
| 文件传输任务 | `xfer:<transfer_id>` | 传输唯一 ID |
| 剪贴板历史条目 | `clip:<entry_id>` | 引擎维护的递增/哈希条目 ID |

#### 选择器解析顺序（服务端统一实现，CLI 与脚本一致）
当参数接受 `<target>` 选择器时，按以下严格顺序解析：
1. **上下文快捷选择器**（以 `@` 开头）：
   - `@cursor`：光标当前所在活动物理屏；若会话锁屏或光标不在任何活动屏范围内，返回确定性错误 `CURSOR_UNAVAILABLE`（绝不静默回退到屏幕 0）。
   - `@selected`：当前配置/运行时选中的显示器；若为空则返回 `SELECTOR_EMPTY`。
   - `@builtin`：本机内建屏；无内建屏则返回 `NOT_FOUND`。
   - `@all`：仅对支持批量操作的命令合法（亮度、切源、唤醒、刷新），否则返回 `INVALID_PARAMS`。
2. **精确规范 ID 匹配**：完全等于 `id` 或去掉前缀后的规范值。
3. **唯一别名/名称匹配**：大小写不敏感精确匹配用户自定义别名或系统显示名。
4. **唯一规范 ID 短前缀匹配**（长度 ≥ 4 字符）：匹配唯一候选时命中。
5. **歧义处理**：步骤 3 或 4 若命中 ≥ 2 个候选，**立即拒绝执行**并返回 `AMBIGUOUS_TARGET` 及全部候选列表 `data.candidates = [{id, name, channel}]`，绝不盲猜。

### 3.2 传输层、帧格式与双通道鉴权

- **线协议**：UTF-8 **JSON-RPC 2.0**，采用 **NDJSON（`\n` 分隔单行 JSON 对象）** 帧定界；单帧硬上限 `4 MiB`（超限返回 `-32600` 并不断开连接；缩略图/快照分页或按需拉取，杜绝 Windows `WM_COPYDATA` 128 KiB 裁剪问题）。
- **连接初始化握手**：客户端连接后首条请求建议调用 `rpc.hello` 协商 `protocol_version: 1`、`client_kind: "cli" | "gui" | "mcp" | "agent"`、`client_version` 与 `capabilities`，服务端回传 `engine_version`、`host_id`、`platform`、`channel: "control" | "agent"`、`protocol_version`。
- **OS 级鉴权与双通道隔离**：
  1. **主控制面通道**（`engine.sock` / `\\.\pipe\MiDisplayEngine_<SID>`）：
     - **macOS**：`chmod 0600`；服务端 `accept()` 后立即调用 **`getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &xucred, ...)`** 校验 `xucred.cr_uid == geteuid()`（注：Darwin 无 `SO_PEERCRED`），并经 `LOCAL_PEERPID` 记录客户端 PID 用于日志与冲突诊断。
     - **Windows**：`CreateNamedPipeW` 设置 `PIPE_REJECT_REMOTE_CLIENTS`（拒接 SMB 远端连接）与显式 `SECURITY_ATTRIBUTES` 受保护 DACL（仅允许当前用户 SID 与 `SYSTEM` 读写），经 `GetNamedPipeClientProcessId` 记录客户端 PID。
  2. **受限 Agent 通道**（`engine-agent.sock` / `\\.\pipe\MiDisplayAgent_<SID>`）：
     - 同样执行同用户 OS 凭证校验；
     - **服务端强制身份覆盖**：任何经此通道进入的请求，无论客户端传参如何，服务端**无条件强制 `MdIntentOrigin::AiAgent`** 并受 `AgentGate` 租约、敏感边界挂起、人类 `<1ms` 抢占与 Keyed-BLAKE3 审计链管控。

### 3.3 完整 JSON-RPC 2.0 方法表（16 领域全覆盖）

> 权限分级标注：`R` = 只读查询、`W` = 常规控制/配置写入、`S` = 敏感/高危操作（不回显明文密钥、支持审计、CLI 需 `--yes`）、`H` = 强人工确认（严禁 CLI `--yes` 越权，见 §4.2）、`V` = 强 GUI 视觉依赖（无 GUI 且未传 `launch_ui` 返回 `GUI_NOT_CONNECTED`）。

| 领域 | JSON-RPC 方法名 | 核心参数摘要 | 旧 GPUI `op` / 原生能力对照 | 级别 |
| :--- | :--- | :--- | :--- | :---: |
| **RPC / 守护进程** | `rpc.hello` | `{protocol_version, client_kind, client_version}` | 新增 | `R` |
| | `daemon.status` | `{}` → `{pid, version, commit, uptime_s, mode, ui_connected, config_path, ipc_path, memory_rss_bytes, rust_core}` | `pref.refresh` | `R` |
| | `daemon.stop` / `daemon.restart` | `{graceful?: bool, restore_displays?: bool}` | 退出恢复链路 | `W` |
| | `daemon.permissions` | `{refresh?: bool}` → 6 项 macOS TCC / Win InputService & 防火墙状态 | `pref.refresh`, `peer.check` | `R` |
| | `daemon.open_permission_settings` | `{kind: "accessibility"\|"bluetooth"\|"network"\|"login_approval"\|"input_service"}` | `pref.access/bluetooth/network/approval`, `peer.permission/network` | `W` |
| **UI 控制** | `ui.status` | `{}` → `{connected, pid, open_windows, active_page}` | 新增 | `R` |
| | `ui.open` / `ui.close` / `ui.toggle` | `{surface?: "panel"\|"center"\|"synergy"\|"audio"\|"preferences"}` | `md_request(1/2/5/12/14)` | `W` |
| | `ui.quit` | `{}`（仅退出 GUI，保持引擎常驻） | `md_request(6)` | `W` |
| | `ui.preview_hud` / `ui.test_notice` | `{}` | `pref.preview`, `pref.test` | `V` |
| **事件订阅** | `events.subscribe` / `events.unsubscribe` | `{topics: ["all"\|"display"\|"layout"\|"peer"\|"kvm"\|"clipboard"\|"transfer"\|"audio"\|"config"\|"daemon"\|"ui"\|"update"\|"agent"], include_snapshot?: bool}` | 替代整包轮询 | `R` |
| | `state.snapshot` | `{domains?: [...]}` → 完整规范稳定 ID 状态树 | 替代 `md_live_snapshot` | `R` |
| **配置管理** | `config.get` | `{key?: "section.field"}`（脱敏，绝不含密钥） | 新增 | `R` |
| | `config.set` | `{entries: {"section.field": value}, dry_run?: bool}` | 覆盖全部设置项 | `W` |
| | `config.unset` | `{keys: [...]}`（恢复默认值） | 新增 | `W` |
| | `config.validate` | `{toml_text?: string}` → `{valid, errors[]}` | 新增 | `R` |
| | `config.reload` | `{}`（强制重读磁盘 `config.toml`） | 新增 | `W` |
| | `config.export` / `config.import` | `{format: "toml"\|"json", replace?: bool, dry_run?: bool}` | 新增 | `W`/`S` |
| | `config.migrate` | `{check_only?: bool, force?: bool}` | 旧配置迁移 | `W` |
| **显示器控制** | `display.list` / `display.get` | `{target?}` → 完整物理/智能/DDC/端口/模式/刷新率/亮度/开关状态 | `Snapshot.displays` | `R` |
| | `display.refresh` / `display.select` | `{target?}` | `refresh`, `select` | `W` |
| | `display.set_brightness` | `{target, value: 0..100, delta?: i32}` | `light` | `W` |
| | `display.set_power` / `display.wake_all` | `{target, on: bool}` / `{}` | `power`, `all` | `W` |
| | `display.set_input` | `{target, input: "dp"\|"hdmi1"\|"hdmi2"\|"usbc"\|vcp_code, sync?: bool}` | `input`, `hw.input`, `sync` | `W` |
| | `display.set_picture` / `display.set_dimming` | `{target, mode: "standard"\|"game"\|"movie"}` / `{target, level: "off"\|"low"\|"medium"\|"high"}` | `picture`, `dimming` | `W` |
| | `display.set_contrast` | `{target, value: 0..100}` | `contrast` | `W` |
| | `display.set_rotation` | `{target, degrees: 0\|90\|180\|270}` | `rotation` | `W` |
| | `display.set_mode` / `display.set_refresh_rate` | `{target, mode_id\|width+height+hidpi}` / `{target, hz}` | `displayMode`, `refreshRate` | `W` |
| | `display.identify` | `{target?, targets?: [{id, number, name}]}` | `identify`, `layout.identify` | `W` |
| | `display.rename` | `{target, name: 1..16 chars}` | `profileName`, `code 109` | `W` |
| | `display.set_port_host` | `{target, port, host: "mac"\|"win"\|"auto"}` | `mac`, `win`, `auto` | `W` |
| | `display.swap_binding` | `{target_a, target_b}` | `swap` | `W` |
| | `display.rebuild_topology` / `display.handoff_cancel` | `{target?, proxy_via_peer?: bool}` / `{cancel_id?}` | `rebuild`, `hw.rebuild`, `hw.cancel` | `W` |
| | `display.probe_ddc` / `display.set_backend` / `display.set_inches` | `{target}` / `{target, backend}` / `{target, inches\|null}` | `probe`, `backend`, `inches` | `W` |
| | `display.ddc_port_add` / `edit` / `remove` / `reset` / `learn` / `save_port` / `pull` | `{target, opcode?, code?, label?}` | `portAdd/Edit/Remove/Reset/learn/savePort/pull` | `W` |
| | `display.smart_scan` / `adb_set_address` / `adb_test` / `adb_bind` / `adb_move` / `adb_unbind` / `adb_restart` | `{target?, address?, enabled?}` | `scan/address/test/bind/move/unbind/adb/restart` | `W`/`S` |
| | `display.ble_discover` / `ble_stop_discover` / `ble_pair` / `ble_deploy` / `ble_repair` / `ble_set_enabled` / `smart_forget` | `{target, device_id?, token_secret?}` | `discover/endDiscovery/pair/deploy/repair/ble/forget` + `midisplay://provision` | `S` |
| **空间排列与标定** | `layout.get` | `{}` → 统一毫米布局、屏幕矩形、接缝状态、标定状态 | `Snapshot.layout` | `R` |
| | `layout.move` / `layout.commit` / `layout.undo` | `{moves: [{id, x_mm, y_mm}]}` | `layout.move/commit/undo` | `W` |
| | `layout.set_seam_warp` | `{enabled: bool}` | `layout.warp` | `W` |
| | `layout.calibrate_start` / `finish` / `cancel` | `{}` | `layout.start/finish/cancel` | `W` |
| **物理拓扑图** | `topology.get` | `{}` → 合并物理屏、疑似合并组、端口连线 | `Snapshot.layout.topology` | `R` |
| | `topology.merge` / `separate` / `split` | `{ids: [...] \| suspect_id}` | `layout.topo.merge/separate/split` | `W` |
| | `topology.wire` / `activate` / `set_brightness` | `{monitor_id, port_id, host\|mode\|value}` | `layout.topo.wire/activate/light` | `W` |
| | `topology.port_add` / `port_label` / `port_remove` | `{monitor_id, port_id?, kind?, label?}` | `layout.topo.portAdd/portLabel/portRemove` | `W` |
| **双机协同（Peer）** | `peer.status` / `peer.scan` | `{}` → 本机、已连/已信主机、发现列表、链路诊断 | `Snapshot.collaboration`, `peer.scan` | `R` |
| | `peer.connect` / `peer.disconnect` / `peer.reconnect` / `peer.resume_slot` | `{host_id \| address}` | `peer.connect/manual/disconnect/reconnect/resumeSlot` | `W` |
| | `peer.approve` / `peer.reject` / `peer.forget` | `{host_id}` | `peer.approve/reject/forget` | `S` |
| | `peer.ddc_pull` / `peer.ddc_push` | `{display_id, input?}` | `peer.pull`, `peer.push` | `W` |
| **软 KVM** | `kvm.status` | `{}` → 跨屏模式、锁屏状态、活跃焦点主机、鼠标速度、服务状态 | `Snapshot.collaboration.kvm` | `R` |
| | `kvm.set_crossing` / `kvm.set_lock` / `kvm.reclaim` | `{enabled: bool}` / `{locked: bool}` / `{}` | `peer.cross/lock/unlock/reclaim` | `W`/`S` |
| | `kvm.set_focus_follow` / `kvm.set_mouse_speed` | `{enabled: bool}` / `{peer_id, percent: 25..200}` | `peer.follow`, `peer.mouse_speed` | `W` |
| | `kvm.focus_host` | `{host_id}` | `MdIntentKind::KvmFocusHost` | `S` |
| **剪贴板** | `clipboard.status` / `clipboard.history` | `{limit?: u32}` | `Snapshot.collaboration.clips` | `R`/`S` |
| | `clipboard.set_enabled` / `clipboard.set_paste_dir` | `{enabled: bool}` / `{path: string}` | `peer.sync`, `peer.choose` | `W` |
| | `clipboard.paste_armed` / `clipboard.discard_armed` | `{dest_dir?: string}` / `{}` | `peer.paste`, `peer.discard` | `S` |
| | `clipboard.copy_item` / `clipboard.clear_history` | `{entry_id}` / `{}` | `peer.copy`, `peer.clear` | `S` |
| **文件传输** | `transfer.list` | `{include_finished?: bool}` | `Snapshot.collaboration.transfers/finished` | `R` |
| | `transfer.pause` / `resume` / `cancel` / `dismiss` / `reveal` | `{transfer_id}` | `peer.pause/resume/cancel/dismiss/reveal` | `W` |
| **跨设备音频** | `audio.status` | `{}` → 主机、输出、麦克风、路由矩阵、AEC、校准态 | `Snapshot.audio` | `R` |
| | `audio.rescan` / `audio.calibrate` / `audio.disconnect_output` | `{endpoint_id?}` | `audio.rescan/calibrate/disconnect` | `W` |
| | `audio.set_route` / `audio.set_volume` / `audio.set_mute` / `audio.set_focus` | `{source_id?, target_id, enabled?\|volume?: 0..100\|muted?: bool}` | `audio.route/enable/volume/mute/master/focus` | `W` |
| | `audio.set_options` | `{aec?, capture_keys?, routing_mode?, view_mode?, show_in_panel?, offset_ms?}` | `audio.aec/keys/dial/show` + 声学偏移 | `W` |
| **全局快捷键** | `hotkey.list` / `hotkey.set` / `hotkey.clear` / `hotkey.reset` | `{slot: "kvm_toggle"\|"brightness_up"\|"brightness_down"\|"input_dp"\|..., combo?, target?}` | `peer.record/resetKey`, `pref.recordBrightness*/clear*`, `InputHotkeyStore` | `W` |
| **诊断与日志** | `diag.report` / `diag.export` / `diag.clear_logs` / `diag.open_logs` | `{output_path?, include_display_compat?: bool}` | `report`, `pref.export/clear/logs` | `R`/`W` |
| **软件更新** | `update.check` / `update.status` / `update.install` / `update.cancel` | `{allow_cert_change?: bool}` | `pref.check/install/cancel` | `R`/`S` |
| **AI Agent 闸门** | `agent.status` | `{}` → `{auth_level, session_state, lease_id, ttl_remaining_ms, sensitive_boundary}` | `AgentGate` 状态 | `R` |
| | `agent.set_off` / `agent.pause` / `agent.revoke` | `{reason?}`（允许无交互安全降级/切断） | `AgentSetAuthLevel(Off)`, `Pause`, `Revoke` | `W` |
| | `agent.request_elevation` / `agent.request_resume` | `{target_level: "observe"\|"interactive"}`（仅触发带外人工确认，不直接生效） | `AgentSetAuthLevel`, `Resume` | `H` |
| | `agent.audit_export` / `agent.audit_verify` | `{output_path?}` → `{valid, entries, tail_seq, tail_hash}` | `md_agent_export_audit_jsonl` / `verify` | `R` |

### 3.4 服务端推送事件流（JSON-RPC Notifications）

订阅 `events.subscribe` 后，引擎通过 JSON-RPC Notification（无 `id` 字段）实时推送增量事件，同时驱动 `midisplay watch` 与 `MiDisplayUI` 实时渲染：

```json
{
  "jsonrpc": "2.0",
  "method": "event",
  "params": {
    "seq": 1042,
    "ts_utc_ms": 1798876800123,
    "topic": "display",
    "kind": "display.brightness_changed",
    "structural": false,
    "payload": {
      "display_id": "disp:uuid:37D8832A-...",
      "brightness": 72,
      "source": "hardware_readback"
    }
  }
}
```

- **`structural` 布尔标记（保护 `f1f1807` 体验关键字段）**：仅当增删显示器/增删合并组/变更会话目录时置 `true`；普通亮度/音量/进度/电平变化恒为 `false`，供 `MiDisplayUI` 适配层严格维持 `live.rs` 的 `generation` 不变式，避免打断活跃滑块、菜单或布局拖拽。

### 3.5 错误码与 CLI 确定性退出码对照表

| JSON-RPC `error.code` | 机器可读 `error.data.code` | CLI 退出码 | 语义与处理指引 |
| :---: | :--- | :---: | :--- |
| *(成功)* | `OK` | `0` | 操作成功 |
| `-32603` | `INTERNAL_ERROR` | `1` | 未知内部错误 |
| `-32602` / `-32600` | `INVALID_PARAMS` / `INVALID_CONFIG` | `2` | 参数/TOML 语法或校验错误（附带字段路径/行号） |
| `-32001` | `ENGINE_NOT_RUNNING` / `IPC_UNAVAILABLE` | `3` | 引擎未运行（且 `--no-autostart`）或本地 IPC 不可达 |
| `-32002` | `NOT_FOUND` / `AMBIGUOUS_TARGET` / `SELECTOR_EMPTY` / `CURSOR_UNAVAILABLE` | `4` | 资源不存在、选择器歧义（附 `candidates[]`）或上下文无效 |
| `-32003` | `PERMISSION_DENIED` / `AGENT_GATE_DENIED` / `HUMAN_CONFIRM_REQUIRED` | `5` | 缺少 OS 权限（TCC/InputService）、`AgentGate` 拒绝或需带外人工确认 |
| `-32004` | `HARDWARE_FAILED` / `TIMEOUT` / `PEER_UNAVAILABLE` | `6` | BLE/ADB/DDC/音频硬件或对端链路失败/超时 |
| `-32005` | `CONFLICT` / `STALE_REVISION` / `CONFIRMATION_REQUIRED` | `7` | 并发版本冲突、抗无屏保护拦截或非 TTY 破坏性操作缺 `--yes` |
| `-32006` | `GUI_NOT_CONNECTED` | `8` | 强视觉命令执行时未连接 GUI 且未传 `--launch-ui` |
| `-32007` | `NO_GUI_SESSION` / `UNSUPPORTED_PLATFORM` | `9` | macOS 无活动 `gui/<uid>` 图形会话（如纯 SSH 无登录用户）或平台不支持该能力 |
| `-32008` | `CANCELLED` | `10` | 操作被取消（如用户取消更新或中断） |

---

## 第 4 章：安全边界、多客户端并发与 `AgentGate` 集成规范

### 4.1 威胁模型与同 UID 边界声明

- **明确信任边界**：在 macOS / Windows 上，运行在当前登录用户非沙箱 Shell 中的进程拥有与用户自身完全相同的 OS UID / SID，天然处于同一操作系统的用户信任域内。因此主控制面通道（`engine.sock` / `MiDisplayEngine_<SID>`）的 OS 凭证校验防范的是**跨用户/远端网络未授权访问**，而非同 UID 非沙箱恶意进程。
- **真正隔离 AI Agent / MCP 的机制**：需隔离的 AI Agent、容器化工作区与未来 `midisplay-mcp` 必须仅挂载/连接**受限 Agent 通道**（`engine-agent.sock` / `MiDisplayAgent_<SID>`），由引擎服务端在传输层无条件强制赋予 `MdIntentOrigin::AiAgent`。

### 4.2 `AgentGate` 防绕过与防自提权硬约束

1. **严禁 CLI `--yes` 提权或恢复租约**：
   - `midisplay agent auth ...` 或任何 CLI 命令**绝不允许**仅凭 `--yes` 合成 `MD_INTENT_FLAG_USER_CONFIRMED`。
   - CLI 无交互允许的操作**仅限于安全侧**：`agent status`、`agent set-off`（映射到 `MdIntentOrigin::System` 降级至 `Off`）、`agent pause`、`agent revoke`、`agent audit export`、`agent audit verify`。
   - 将 `AgentAuthLevel` 从 `Off` 提升至 `ObserveOnly`/`Interactive`，或从 `PausedByHuman`/`AwaitingConfirm` 恢复租约，必须由引擎触发**带外物理人工验证**（GUI 明确确认点击、macOS `LocalAuthentication` Touch ID/密码弹窗、Windows 用户验证或物理快捷键和弦）后才可置位 `MD_INTENT_FLAG_USER_CONFIRMED`。
2. **修复 `core-rs` 既有代码缺陷与扩展标志位**：
   - **修复 `ObserveOnly` 只读拦截 Bug**：修改 `core-rs/crates/midisplay-runtime/src/agent_gate.rs:1217`，当 `is_read_only == true` 时同时放行 `AgentSessionState::ObserveOnly` 与 `AgentSessionState::Active`（当前误拒 `ObserveOnly` 租约下的只读查询）。
   - **新增 CLI 来源审计位**：在 `core-rs/crates/midisplay-proto/src/intent.rs` 中不改变低 2-bit `MD_INTENT_ORIGIN_MASK`（保持 ABI 兼容），追加定义 `pub const MD_INTENT_FLAG_CLI_ORIGIN: u32 = 1u32 << 10;`。主通道人类本机 CLI 映射 `LocalUi | MD_INTENT_FLAG_CLI_ORIGIN`；显式 `--actor agent` 或来自 Agent 专用通道的请求映射 `AiAgent | MD_INTENT_FLAG_CLI_ORIGIN`。
3. **主 CLI 协作护栏**：若 CLI 未显式传 `--actor`，检测到常见 Agent 运行环境标记（`MIDISPLAY_ACTOR=agent`、`CLAUDECODE`、`CODEX_SANDBOX`、`CURSOR_AGENT`、`ANTIGRAVITY_CLI`、`MCP_SERVER_NAME`）时自动默认启用 `--actor agent`，并默认路由至受限 Agent 通道（存在时）受 `AgentGate` 与 Keyed-BLAKE3 审计链管控。

### 4.3 密钥输入与输出卫生

- **输入禁止裸参数**：BLE 配对 Token 等任何密钥在 CLI 中**禁止**通过位置参数或普通 `--token <secret>` 传入（防 `ps`/Shell history 泄露），仅支持 `--token-stdin`、`--token-file <path>` 或环境变量 `MIDISPLAY_BLE_TOKEN`（读取后立即从内存零化）。
- **输出零明文回显**：`config get`、`config export`、`display list --json`、`diag export` 均永不输出 BLE Token 或 Peer 私钥，仅展示布尔态 `has_token: true` 与掩码摘要；日志继续沿用 `AppLogger` 全链路脱敏。

---

## 第 5 章：`midisplay` CLI 完整命令手册与生命周期契约

### 5.1 全局选项与输出契约

```text
midisplay [GLOBAL OPTIONS] <DOMAIN> <ACTION> [ARGS...]

全局选项:
  --json                       输出稳定机器可读 JSON（默认 TTY 为紧凑表格，管道/非 TTY 仍保持简洁或显式 --json）
  --format <table|json|jsonl|plain>  指定输出格式（watch 默认在 --json 下输出 NDJSON/jsonl）
  --config-dir <path>          覆写配置与隔离目录（等价 MIDISPLAY_CONFIG_DIR）
  --endpoint <path>            显式指定 UDS 路径或 Windows Named Pipe
  --timeout <ms>               单次 RPC 超时毫秒数（默认 10000）
  --no-autostart               引擎未运行时不自动拉起，直接返回退出码 3 (ENGINE_NOT_RUNNING)
  --launch-ui                  强视觉命令在无 GUI 时按需拉起 MiDisplayUI
  -y, --yes                    确认非提权类破坏性操作（forget/unbind/clear/import --replace/update install）
  --dry-run                    仅校验参数/配置与目标解析，不产生实际变更
  --actor <human|agent>        显式声明调用角色（协作护栏，受限通道由服务端强制覆盖）
  -q, --quiet / -v, --verbose  精简输出或输出 IPC 调试诊断
```

- **非交互铁律**：当 `stdin` 非 TTY 时，CLI **绝不**挂起等待用户输入；任何缺少必填参数或破坏性操作缺少 `--yes` 时立即以对应退出码（`2` 或 `7`）与结构化 JSON 错误退出。
- **JSON 统一信封**（启用 `--json` 时）：
  - 成功：`{"ok": true, "code": "OK", "data": ...}`
  - 失败（写入 `stderr`，同时按 §3.5 退出码退出）：`{"ok": false, "code": "AMBIGUOUS_TARGET", "message": "...", "details": {...}}`

### 5.2 全部 16 领域子命令总览（100% 取代原 GUI 交互弹窗）

| 领域 | 核心子命令示例 | 原 GUI 弹窗的参数化替代 |
| :--- | :--- | :--- |
| **`daemon`** | `status`, `start [--headless\|--with-tray]`, `stop`, `restart`, `permissions [--refresh]`, `open-settings <kind>`, `install-cli` | 新增守护进程管理 |
| **`ui`** | `status`, `open [panel\|center\|synergy\|audio\|preferences]`, `close`, `toggle`, `quit`, `preview-hud`, `test-notice` | 独立控制可选 GUI |
| **`config`** | `path`, `get [key]`, `set <key> <val> ...`, `unset <key>`, `validate [file]`, `reload`, `export [--format toml\|json]`, `import <file> [--replace --yes]`, `migrate [--check\|--from-legacy]` | 覆盖全部偏好与多机同步 |
| **`display`** | `list`, `get <t>`, `refresh`, `select <t>`, `brightness <t> <0..100\|+10\|-10>`, `power <t> <on\|off>`, `wake-all`, `input <t> <dp\|hdmi1\|hdmi2\|usbc\|code> [--sync]`, `picture <t> <standard\|game\|movie>`, `dimming <t> <off\|low\|medium\|high>`, `contrast <t> <0..100>`, `rotation <t> <0\|90\|180\|270>`, `mode <t> <mode_id\|WxH[@hidpi]>`, `hz <t> <rate>`, `identify [t]`, `rename <t> <name>`, `port-host <t> <port> <mac\|win\|auto>`, `swap <t1> <t2>`, `rebuild [t] [--proxy]`, `ddc probe\|backend\|inches\|port-add\|port-edit\|port-remove\|port-reset\|learn\|save-port\|pull`, `adb scan\|address\|test\|bind\|move\|unbind\|enable\|disable\|restart`, `ble discover\|pair\|deploy\|repair\|enable\|disable`, `forget <t> --yes` | 取代 `NativePrompt` 重命名、输入 IP、输入英寸、增改 DDC 端口、BLE 配对（`--device-id` + `--token-stdin`/`--token-file`）与删除确认 |
| **`layout`** | `get`, `move <t> <dx> <dy>`, `commit --pos <t>=<x>,<y> ...`, `undo`, `seam-warp <on\|off>`, `calibrate start\|finish\|cancel` | 拖拽/标定全 CLI 化 |
| **`topology`** | `get`, `merge <id1> <id2>`, `separate <suspect_id>`, `split <monitor_id>`, `wire <monitor_id> <port_id> <mac\|win\|none>`, `activate <monitor_id> <port_id> [--hardware\|--mark-only]`, `brightness <monitor_id> <0..100>`, `port-add\|port-label\|port-remove` | 取代端口标签弹窗 |
| **`peer`** | `status`, `scan`, `connect <host_id\|ip>`, `approve <host_id>`, `reject <host_id>`, `disconnect`, `reconnect`, `resume <slot>`, `forget <host_id> --yes`, `pull <display>`, `push <display>` | 取代手动输 IP 与忘记对端确认弹窗 |
| **`kvm`** | `status`, `crossing <on\|off>`, `lock <on\|off>`, `reclaim`, `focus-follow <on\|off>`, `mouse-speed <peer> <25..200>`, `focus <host_id>` | 全参数化控制 |
| **`clipboard`** | `status`, `sync <on\|off>`, `paste-dir [path]`, `paste [--dest <dir>]`, `discard`, `history [--limit N]`, `copy <entry_id>`, `clear --yes` | 取代目录选择框 `NSOpenPanel` / `IFileOpenDialog` |
| **`transfer`** | `list [--all]`, `pause <id>`, `resume <id>`, `cancel <id>`, `dismiss <id>`, `reveal <id>` | 并行传输全控制 |
| **`audio`** | `status`, `rescan`, `calibrate [endpoint]`, `route <src> <dst> <on\|off>`, `volume <target> <0..100>`, `mute <target> <on\|off>`, `focus <endpoint>`, `disconnect <output>`, `aec <on\|off>`, `keys <on\|off>`, `routing-mode <mode>`, `offset <endpoint> <ms>` | 全矩阵/增益/校准 CLI 化 |
| **`hotkey`** | `list`, `set <slot> <combo> [--target <t>]`, `clear <slot>`, `reset [slot]` | 取代录键弹窗，直接传入规范键位串如 `Ctrl+Cmd+K` |
| **`diag`** | `report [--display-compat]`, `export --out <file>`, `clear-logs --yes`, `open-logs` | 取代 `NSSavePanel` / `GetSaveFileNameW` |
| **`update`** | `check`, `status`, `install [--yes]`, `cancel` | 取代更新确认弹窗，执行无头校验与原态恢复 |
| **`agent`** | `status`, `off`, `pause`, `revoke`, `request-elevation <observe\|interactive>`, `audit export [--out <file>]`, `audit verify [file]` | 严格服从 §4.2 防自提权边界 |
| **`watch`** | `watch [--topics display,audio,...] [--snapshot]` | 长连接 NDJSON 实时事件流，适配脚本与 AI Agent |

### 5.3 生命周期联动与 macOS TCC 归因安全拉起协议

| 触发场景 | macOS 行为 | Windows 行为 |
| :--- | :--- | :--- |
| **双击应用图标 / 快捷方式** | `MiDisplay.app` 启动（或复用运行中引擎接收 `applicationShouldHandleReopen`）→ 确保引擎就绪并拉起/前置 `Contents/Helpers/MiDisplayUI.app` | `midisplayd.exe`（无 `--daemon`）启动或向既有实例发唤醒 → 确保引擎与托盘就绪并拉起/前置 `MiDisplayUI.exe` |
| **关闭 / 退出 GUI 窗口** | 默认仅退出 `MiDisplayUI.app`，引擎继续后台常驻；菜单另提供「完全退出 MiDisplay 服务」调用 `daemon.stop` | 关闭面板/控制中心可退出 `MiDisplayUI.exe`，`midisplayd.exe` + 轻量 Win32 托盘继续常驻（`<15 MiB`）；托盘右键「退出」调用 `daemon.stop` |
| **单开 `MiDisplayUI.app`（如用户将其固定到 Dock）** | `MiDisplayUI.app` 发现引擎未连时，经 LaunchServices 自动拉起 `MiDisplay.app --daemon` 再建立 UDS 连接 | `MiDisplayUI.exe` 发现管道未就绪时，自动以 `--daemon` 拉起 `midisplayd.exe` 并等待管道就绪 |
| **开机自启** | `SMAppService.mainApp` 启动 `MiDisplay.app`；引擎读取 `config.toml` `daemon.startup_mode`：`headless` 仅跑无头引擎，`engine_and_tray` 同步拉起 `MiDisplayUI.app --tray` | `HKCU\...\Run\MiDisplay` 启动 `midisplayd.exe --login`；读取 `daemon.startup_mode`：`headless` 不建托盘，`engine_and_tray` 仅建轻量 Win32 托盘（不预启 GPUI） |
| **引擎未运行时敲 CLI（默认自动拉起）** | **严禁 `posix_spawn` 直接启动引擎**（防 Terminal/iTerm2/Cursor/`sshd` 污染 TCC 责任进程归因）。CLI 先探测控制台 `gui/<uid>` 活动会话（无会话则返回退出码 `9` `NO_GUI_SESSION`），随后调用 `launchctl asuser <uid> /usr/bin/open -g -j -n -a <MiDisplay.app> --args --daemon`，轮询等待 `engine.sock` 就绪（≤ 5s）后继续执行请求 | CLI 以 `CREATE_BREAKAWAY_FROM_JOB | DETACHED_PROCESS` 启动 `{app}\midisplayd.exe --daemon`，轮询等待 Named Pipe 就绪（≤ 5s）后继续执行请求 |

---

## 第 6 章：`core-rs` Crate 分层与 `ui-gpui` 统一 IPC 适配架构

### 6.1 Crate 分层规划与 `dag_guard.rs` 演进

为同时满足 `core-rs`（`edition = "2021"`, `rust-version = "1.81"`, 零 `tokio`）与 `ui-gpui`（`edition = "2024"`, Rust `1.100.1`, `resolver = "3"`）的无缝共享：

- 新增两个 crate（均采用 **`edition = "2021"`、`rust-version = "1.81"`、零 `tokio`/`async-std`**，可被 `core-rs`、`midisplay-ffi-c` 与 `ui-gpui` 直接 path 依赖）：
  1. **`core-rs/crates/midisplay-control`**（依赖 `midisplay-proto`、`serde`/`serde_json`、`toml_edit`、`blake3`、`mio`）：
     - 统一配置模型（`config.toml` / `state.json` / `secrets.json`）、`toml_edit` 注释保留编辑器、旧配置迁移器；
     - 统一 JSON-RPC 2.0 协议类型、稳定 ID/选择器解析、错误码与事件模型；
     - `ipc_os` 隔离模块（仅该模块标注局部 `#[allow(unsafe_code)]` 与逐块 `// SAFETY:` 证明）：封装 macOS UDS + `LOCAL_PEERCRED`/`LOCAL_PEERPID`、Windows Named Pipe + SID DACL / DPAPI、文件锁与父目录监听；
     - 双通道非阻塞/线程池 JSON-RPC Server（供 `midisplay-ffi-c` 暴露给 Swift/C++ 引擎宿主）与同步/流式 JSON-RPC Client（供 `midisplay-cli` 与 `ui-gpui` 复用）。
  2. **`core-rs/crates/midisplay-cli`**（二进制产物 `midisplay`，仅依赖 `midisplay-control`、`midisplay-proto`、`clap`）：
     - **零链接** `midisplay-runtime`/`audio`/`synergy`/`gpui`，保持 ~2–4 MB 体积与 `<10ms` 冷启动。
- **同步更新 [dag_guard.rs](../core-rs/crates/midisplay-sim/tests/dag_guard.rs)**：将 `midisplay-control` 与 `midisplay-cli` 加入 `EXPECTED_MEMBERS` 与 `ALLOWED_EDGES`（保持 `BANNED_CRATES` 禁 `tokio` 等规则不变）。
- **C ABI 扩展（`midisplay-ffi-c`）**：遵循现有增量追加原则，新增 `md_control_*` 函数族（启动/停止双通道 IPC Server、读取/热重载/原子提交三层配置、投递服务端事件、注册宿主方法分发回调），零破坏现有 87 个 `md_*` 符号。

### 6.2 `ui-gpui` 统一 Rust JSON-RPC 客户端与 `live::Snapshot` 适配层

- **体量与边界定位**：现网双端桥接合计约 13,000 行（macOS `DisplaySession` 3,241 行 + Windows `bridge_*.hpp` 8,564 行 + `host.cpp` 1,345 行）。本方案在 `ui-gpui` 内构建约 **3,500–4,500 行** 的跨平台 Rust 适配模块 `ui-gpui/src/ipc_adapter/`：
  - 连接主控制面通道（UDS / Named Pipe），首连拉取 `state.snapshot` 并订阅 `events.subscribe`；
  - 将规范稳定 ID 状态树确定性映射为现有 [ui-gpui/src/live.rs](../ui-gpui/src/live.rs) 的 `Snapshot` 视图 DTO（内部维护单调稳定的本地 `u32` 映射表与 `TOPOLOGY_HANDLE_FLAG`）；
  - 将 `live::Request` 动作翻译为标准 JSON-RPC 2.0 方法调用（彻底淘汰 macOS 进程内 `DisplaySession` 与 Windows `WM_COPYDATA` + `bridge_*.hpp`）。
- **`generation` 不变式严格守卫（保护 `f1f1807` 零回归）**：
  - 仅在收到 `structural == true` 事件或连接重建时递增 `live::Snapshot.generation`；亮度/音量/进度/在线态刷新恒不递增 `generation`，确保活跃滑块、菜单、空间布局拖拽和 `PendingKey` 乐观状态绝不重置（配专门回归单测锁定）。
- **断线重连与原生壳保留**：
  - 彻底删除 `ui-gpui/windows/host.cpp:95-98` 的 `OnTrayExit` `TerminateProcess` 强杀逻辑，改为断线展示离线横幅 + 指数退避自动重连 + 退出时干净 `NIM_DELETE`。
  - 双端 `MiDisplayUI` 仅保留极薄原生壳（macOS `NSStatusItem` / `NSVisualEffectView` / 交通灯 / 内联 `NSTextField` / `NativePrompt`；Windows `NativePrompt` / 文件对话框 / 录热键窗口子类化），**全部业务与状态逻辑清零**。

### 6.3 无头平滑热更新协议

1. **统一由引擎执行更新**：无论由 GUI 点击还是 `midisplay update install --yes` 触发，均由引擎负责拉取 Release、**双端统一 fail-closed 校验 `SHA256SUMS.txt`**（补齐 macOS [AppUpdater.swift](../macos/Sources/Core/AppUpdater.swift) 此前非 2xx 静默跳过哈希校验的缺口）与签名校验。
2. **更新前状态快照与双进程优雅停机**：
   - 更新前引擎记录 `pre_update_ui_connected`（纯无头 vs 含 GUI）到 `state.json`；
   - 通知所有已连 `MiDisplayUI` 客户端优雅退出，再调用自身退前清理（恢复软关闭屏幕、Gamma 还原、释放单实例锁与互斥量）。
   - macOS 更新脚本、[install.sh](../install.sh) 与 [package-pkg.sh](../scripts/package-pkg.sh) `preinstall` 统一同时优雅终止 `MiDisplayUI` 与 `MiDisplay`，并将 `install.sh:74-81` 的替换后 `SMAppService` 抢跑进程清理逻辑同步补入 `AppUpdater` 与 `.pkg`（防 TCC `-67068`）。
3. **原样恢复**：替换完成后按 `pre_update_ui_connected` 原样拉起——此前纯无头运行则只拉起 `--daemon`，此前开着界面则拉起引擎 + 恢复 `MiDisplayUI`。

---

## 第 7 章：三阶段双端同步实施计划与验收门禁

三个阶段均从 `dev` 派生特性分支推进（遵循 `AGENTS.md` §5），每阶段独立可编译、测试全绿、绝不使任一平台功能断档。

### 7.1 Phase 1：统一契约、三层配置底座、双通道 IPC 与核心 CLI 闭环

**目标**：建立跨平台唯一协议与配置真相源，双端引擎开放双通道 JSON-RPC 2.0，跑通核心 CLI，同时保持双端现有 GUI 100% 可用不断档。

| 模块 | 关键交付与文件写集 |
| :--- | :--- |
| **`core-rs` 契约与 CLI 骨架** | 新增 `core-rs/crates/midisplay-control/`（TOML `toml_edit` 三层存储 + 旧配置迁移 + JSON-RPC 2.0 协议 + `ipc_os` UDS/Pipe/DPAPI + `MIDISPLAY_CONFIG_DIR` 短哈希隔离）、`core-rs/crates/midisplay-cli/`（核心命令：`daemon`/`config`/`display`/`watch`）；更新 `core-rs/Cargo.toml`、`dag_guard.rs`、`midisplay-proto/src/intent.rs`（`MD_INTENT_FLAG_CLI_ORIGIN`）、`midisplay-runtime/src/agent_gate.rs`（修复 `ObserveOnly` 只读 Bug）及 `midisplay-ffi-c` 新增 `md_control_*` C ABI。 |
| **macOS 引擎无头化双入口** | 抽离 `macos/Sources/App/AppState.swift` 与 `ClipboardSyncController.swift` 中残留的 `NSAlert`/`NSOpenPanel`/`NSSavePanel`；`macos/Sources/GPUI/main.swift` 支持 `--daemon` 纯无头 `NSApplication` 事件循环 + 双通道 IPC Server（**Phase 1 默认启动暂保留 `md_run` 进程内 GUI，防 Phase 1 丢界面**）；全量配置读写接入 `midisplay-control` 并短期镜像 `appearance-v1` 等 UI 直读键。 |
| **Windows 引擎配置与 IPC 接入** | `windows/Config.{h,cpp}` 与 `windows/TrayHost.cpp` 接入 `midisplay-control` 三层配置与双通道 Named Pipe JSON-RPC Server，支持 `--daemon` 无托盘纯无头模式；短期镜像 `GpuiPreferences` 直读键；同步改造 `windows/tests/InstallerSmoke.ps1` 与 `windows/tests/TrayMemory.ps1`（适配首次迁移后用 `config.toml` / CLI 播种配置，并新增无头模式 `<15 MiB` 检查）。 |

**Phase 1 强制验收门禁**：
- `(cd core-rs && cargo test --workspace)`（含更新后的 `dag_guard`、`agent_gate` `ObserveOnly` 回归、`toml_edit` 注释保留与防自触发热重载测试）全绿；
- macOS `./test.sh && ./build.sh` 与 Windows `windows/build.ps1` + 单元测试全绿；
- 双端隔离目录（`MIDISPLAY_CONFIG_DIR` + `--no-lan-bind`）下：`midisplay daemon start --headless` → `midisplay config get/set/validate` → `midisplay display list --json` → `midisplay watch --json` 全绿。

---

### 7.2 Phase 2：16 领域 100% CLI 覆盖、双端 GPUI 全面切 IPC 与清理旧胶水

**目标**：所有功能 100% 经规范 JSON-RPC 2.0 暴露，双端 `ui-gpui` 切换为统一独立 IPC 客户端，彻底拔除历史缝合与 `WM_COPYDATA`。

| 模块 | 关键交付与文件写集 |
| :--- | :--- |
| **16 领域全量覆盖** | 补齐双端引擎剩余全部领域 RPC 处理器（`layout`/`topology`/`peer`/`kvm`/`clipboard`/`transfer`/`audio`/`hotkey`/`diag`/`update`/`agent`/`ui`）与 `midisplay-cli` 对应全部子命令（100% 参数化无弹窗）；将剪贴板历史（10 条）、传输归档（20 条）与缩略图元数据迁入双端引擎。 |
| **`ui-gpui` 统一 IPC 适配层** | 新增 `ui-gpui/src/ipc_adapter/`（~3.5–4.5k LOC 规范状态→`live::Snapshot` 投影 + `generation` 不变式严格单测 + 命令翻译 + 断线重连）；移除 `ui-gpui/windows/host.cpp` 中 `WM_COPYDATA` 与 `OnTrayExit` `TerminateProcess` 强杀，删除已被替代的 `ui-gpui/windows/bridge_*.hpp` 业务映射与直接读 `GpuiPreferences` 代码。 |
| **macOS 拆出 `MiDisplayUI.app`** | 在 `macos/Sources/` 拆分引擎目标与薄 `MiDisplayUI` 宿主目标（承载 `NSStatusItem`/`NSVisualEffectView`/`NativePrompt`/内联重命名并内置 `libMiDisplayGallery.dylib`）；`MiDisplay.app` 设 `LSUIElement=true` 并移除 `md_run` 反向启动；**删除 `ui-gpui/mac-bundle/` 98 符号缝合静态库**，引擎仅链接 `libmidisplay_core.a`，GUI 仅链接 `libmidisplay_gpui.a`；移除 Phase 1 遗留键镜像。 |

**Phase 2 强制验收门禁**：
- 16 领域全部子命令在 `--json`、TTY、`--dry-run`、非 TTY 无 `--yes`、`AMBIGUOUS_TARGET`、`GUI_NOT_CONNECTED` 下全绿；
- `ui-gpui` 单测含 `generation` 不变式守卫与 `glass_check` 全绿；
- 关闭/强杀 `MiDisplayUI` 后引擎 KVM / 音频 / 热键 / HDR `AlphaDimmingOverlay` / CLI 全部零中断，重启 `MiDisplayUI` 秒级重连并恢复剪贴板与传输历史。

---

### 7.3 Phase 3：打包分发、安全加固、无头热更新与双端实机回归验收

**目标**：交付生产级零痛点升级体验、完整安全审计与双端硬红线验收。

| 模块 | 关键交付与文件写集 |
| :--- | :--- |
| **macOS 分发、签名与更新** | `build.sh` 升级为 5 步自内向外分层签名（无 `--deep -r`），产出含 `MiDisplay` + `midisplay` + `Helpers/MiDisplayUI.app` 的完整包；`scripts/release-macos-local.sh` 校验 3 个二进制通用架构与无 `cdhash` DR；`scripts/package-pkg.sh` 增建 `/usr/local/bin/midisplay` 软链与双进程停机 + `SMAppService` 抢跑清理；`install.sh` 增非 root 回退 PATH 软链；`AppUpdater.swift` 升级 `SHA256SUMS.txt` 为 fail-closed 并支持按升级前运行态恢复。 |
| **Windows 重命名、隔离工具与安全收口** | `MonitorSwitch.vcxproj` 产出重命名为 `midisplayd.exe`；`InputServiceProtocol.h` / `ServiceMain.cpp` / `InputHelperRuntime.cpp` / `InputServiceClient.cpp` 全部严格收口为仅信任 `midisplayd.exe`；`windows/Adb.cpp` / `Util.h` / `Device.cpp` / `package.ps1` / `.github/workflows/release-windows.yml` 将内置工具迁入 `{app}\tools\`；`MonitorSwitch.iss` 增加 `[InstallDelete]` 清理旧根 `adb.exe`/`MiDisplay.exe`、加 `{app}` 至用户 `PATH`、迁移快捷方式/自启/防火墙；`windows/Updater.cpp` 适配无头原态恢复。 |
| **安全与双端实机回归** | 补齐双通道 `AgentGate` 端到端安全测试（验证 CLI `--yes` 无法提权、`engine-agent.sock` 强制 `AiAgent`、Keyed-BLAKE3 审计链校验率 100%）、macOS LaunchServices CLI 拉起 TCC 归因实机校验、Windows `TrayMemory.ps1` 双模式验证（无头与桌面托盘 `<15 MiB` + 零 `d3d11.dll`），以及 `AGENTS.md` §3.1 要求的 macOS / Windows Release 实机调窗与四态 `glass_check` 回归记录。 |

**Phase 3 最终放行门槛**：
- macOS 实机覆盖升级后 6 项 TCC **0 次重授权**，`codesign --verify --deep --strict` 全绿，Terminal/SSH 触发 CLI 自动拉起不污染 TCC；
- Windows 实机覆盖升级后 `midisplay` 直接在 PowerShell/CMD 可用、`where adb` 绝不指向 MiDisplay 目录、`midisplayd.exe` 闲置内存 `< 15 MiB`、重装 `MiDisplayInputService` 后仅允许 `midisplayd.exe` 连接且拒绝 `midisplay.exe`；
- `AGENTS.md` §3.1 双端三项体验结论、测量日志与对照截图完整归档，无退化项。
