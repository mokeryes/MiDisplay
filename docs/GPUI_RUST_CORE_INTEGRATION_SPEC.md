# MiDisplay `rust-core` + 双端 GPUI 统一集成与对齐总执行规格书

> **文档状态**：`FROZEN-EXECUTABLE-V1`（由 Mission `M0: gpui-rust-core-spec` 基于仓库真实源码全量审计冻结）  
> **适用流水线**：`M1 (rust-core-land-dev)` → `M2 (gpui-core-bootstrap)` → `M3-Mac (mac-gpui-core)` → `M3-Win (win-gpui-parity)` → `M4 (dual-platform-gate)` → `M5 (双端真机联调签收)`  
> **强制上位规范**：根目录 [AGENTS.md](../AGENTS.md)、[DESIGN.md](../DESIGN.md)、[LICENSE](../LICENSE)（`MITNC-1.0`）、[THIRD_PARTY_LICENSES.md](../THIRD_PARTY_LICENSES.md)

---

## 第 1 章：全局基线审计与架构总图

### 1.1 三方 Git 真源基线与分叉拓扑核验

所有路径、符号与行号均针对以下冻结 Git 提交实码审计得出：

| 分支 / 引用 | 冻结提交 SHA | 相对分叉点关系 | 核心承载资产与状态 |
| :--- | :--- | :--- | :--- |
| **`dev`** | `41f28833b42e33800d05689412368286026589cc` | 领先 `e97f3715` **5 个提交** | `MITNC-1.0` 许可证切换、`THIRD_PARTY_LICENSES.md`、`AGENTS.md`、`DESIGN.md`、`docs/RUST_CORE_SPEC.md`、macOS/Windows 现网生产后端 |
| **`feat/rust-core`** | `d4711cbceef9be60ddcbb2a28606919bb7669d65` | `merge-base(dev, feat/rust-core)` = `e97f3715303052760bb4a8570691ff48f4369594`；领先 `e97f3715` **87 个提交** | `core-rs/`（10 个 crates，`edition = "2021"`，`rust-version = "1.81"`，产出 `libmidisplay_core.a` / `midisplay_core.lib`，内置 `bundled-aec3` + `bundled-opus`）、`third_party/libopus`（v1.5.2 48kHz 5ms CELT 裁剪集）、Phase 0 → Phase 3.5 双端桥接与互操作测试 |
| **`codex/gpui-ui`** | `250efde8d56b8306d84014ad2fe229eb017d9f36` | `merge-base(dev, codex/gpui-ui)` = `41f28833`（直接基于 `dev`，落后 `0`，领先 **22 个提交**；与 `codex/gpui-mac`、`codex/gpui-windows` 同 SHA） | `ui-gpui/`（独立 Cargo workspace，Rust `1.100.1`，`edition = "2024"`，`resolver = "3"`，`gpui = "=0.3.0"`）、Mac G0–G9 完整宿主 `ui-gpui/macos/*.swift`、Windows G3 双进程原型 `ui-gpui/windows/*`、`docs/gpui/G0.md` ~ `G9.md` |

#### 三方文件重叠集精确核验结论

1. **`e97f3715..dev` vs `e97f3715..feat/rust-core`**：**`0` 个重叠文件**。`dev` 新增/修改的 7 个文件（`LICENSE`、`README.md`、`README.en.md`、`THIRD_PARTY_LICENSES.md`、`windows/MonitorSwitch.rc`、`windows/package.ps1`、`windows/service/MiDisplayInputService.rc`）在 `feat/rust-core` 分支上均未被修改，M1 合并 `feat/rust-core` 入 `dev` 时 Git 自动无冲突保留 `dev` 版本。
2. **`e97f3715..feat/rust-core` vs `dev..codex/gpui-ui`**：全仓库**仅存在 5 个重叠文件**（逐行合并裁决见 §3.1）：
   - `macos/Sources/App/ClipboardSyncController.swift`
   - `macos/Sources/App/ExternalDisplayController.swift`
   - `macos/Sources/App/ScreenCalibrationController.swift`
   - `windows/AppState.cpp`
   - `windows/build.ps1`

---

### 1.2 已拍板架构决策与红线边界（不可违背）

#### 1.2.1 彻底退役 Legacy UI vs 保留 `rust-core` 后端协议灰度开关

| 维度 | 冻结裁决 | 实施边界 |
| :--- | :--- | :--- |
| **双端主界面（UI 层）** | **GPUI 为双端唯一主界面，彻底退役旧 SwiftUI 与旧 WinUI 3 前端** | **不实现、不维护 `MIDISPLAY_LEGACY_UI=1`** 等双 UI 运行时回退分支；Mac 移出 13 个旧 SwiftUI 视图/入口文件（§4.3），Windows 移出 12 个旧 WinUI 3 C++/WinRT 视图文件及 Windows App SDK 运行时依赖（§5.2）。历史分支 `feat/ui-refactor` 与 `codex/gpui-ui` 保留在 Git 仓库作对照备份，**严禁删除历史分支**。 |
| **`rust-core` 后端/协议灰度开关** | **在 Phase 3.5 → M5 真机联调期间完整保留运行时环境变量开关** | `core-rs` 的 4 项运行时后端环境变量（`MIDISPLAY_AUDIO_BACKEND`、`MIDISPLAY_AUDIO_OPUS_FALLBACK`、`MIDISPLAY_KVM_BACKEND`、`MIDISPLAY_TRANSFER_ENGINE`，默认均为 Rust V3 开启，详见表 1-1）用于 M5 双端真机联调时秒级 A/B 隔离音频/KVM/文件流协议问题，**本轮严禁删除运行时回退能力**；待 M5 真机签收合入 `dev` 后另立清理任务。但已失配的 Windows 编译期死宏 `MIDISPLAY_DISABLE_RUST_CLIPBOARD_BRIDGE` 在 M1 直接清理（§2.1）。 |
| **控制面进程级 IPC** | **现阶段不做 CLI / MCP 进程级解耦** | macOS 保持单进程直接调用进程内组合静态库；Windows 沿用托盘宿主进程 ⇄ GPUI UI 子进程的 `WM_COPYDATA` 通道，将其升级为与 macOS 100% 同构的 UTF-8 JSON Snapshot / Command（§3.3）。 |

**表 1-1：`core-rs` 保留的 4 项后端灰度开关契约（M1–M5 期间默认均为 V3）**

| 环境变量 | 默认值 | 回退旧协议取值 | 持久化键与优先级（Env 最高） | 双端读取位置 |
| :--- | :--- | :--- | :--- | :--- |
| `MIDISPLAY_AUDIO_BACKEND` | `rustSyncV3` | `legacy`, `v2`, `0`, `false` *(注：M1 顺手补齐 Mac 对 `"0"`/`"false"` 的识别)* | 仅环境变量（默认 `rustSyncV3`） | `macos/Sources/Core/Audio/RustAudioSyncBridge.swift:18`<br>`windows/RustAudioSyncBridge.h:70` |
| `MIDISPLAY_AUDIO_OPUS_FALLBACK` | `true`（5ms CELT 自适应降级开启） | `0`, `false`, `off` | Env > Mac `UserDefaults("AudioOpusFallbackEnabled")` | `macos/Sources/Core/Audio/RustAudioSyncBridge.swift:46`<br>`windows/RustAudioSyncBridge.h:139` |
| `MIDISPLAY_KVM_BACKEND` | `rustCoreV3` | `legacy`, `v2`, `0`, `false`, `off` | Env > Mac `UserDefaults("MiDisplay.synergy.kvmEngineV3Enabled")` / Win `HKCU\Software\Wuhan\MiDisplay\KvmEngineV3Enabled` | `macos/Sources/Core/Synergy/RustSynergyBridge.swift:12`<br>`windows/RustSynergyBridge.h:111` |
| `MIDISPLAY_TRANSFER_ENGINE` | `rustCoreV3` | `legacy`, `v2`, `0`, `false`, `off` | Env > Mac `UserDefaults("MiDisplay.synergy.transferEngineV3Enabled")` / Win `ResolveTransferEngineBackendFromEnv` | `macos/Sources/Core/Synergy/RustClipboardFileBridge.swift:18`<br>`windows/RustClipboardFileBridge.h:64` |

#### 1.2.2 双端原生小窗口与系统浮层策略（方案 2A）

为规避输入法组合（IME）、安全令牌粘贴、跨多屏高刷（120/160Hz）透明穿透及多文件悬浮胶囊在主干合流期的回归风险，双端对称采用 **「GPUI 承载快捷面板 + 控制中心 + 常规音量/亮度 HUD + 通知横幅，系统原生轻量窗口承载辅助弹窗与多屏浮层」**：

- **macOS 保留的原生辅助窗口**：
  1. `NativePrompt`（`NSAlert` + `NSTextField` / `NSSecureTextField` 输入与确认框，蓝牙配对 Token 绝不进入 GPUI 模型）及控制中心重命名弹窗（modal `30`）内嵌 AppKit `NSTextField`；
  2. **L07** 原生实屏光学标尺（`ScreenCalibrationController.swift` + `ScreenCalibrationOverlay.swift`）；
  3. **F08** 原生并行文件传输进度胶囊（`TransferCapsuleView.swift`，点击打开 GPUI 控制中心文件传输页）；
  4. 无焦点硬件/拓扑浮层：`AlphaDimmingOverlay.swift`（Tier 4 软件遮罩）、`CursorPortalOverlay.swift`（跨屏边缘辉光与拖拽徽章）、`DisplayIdentifierOverlay.swift` + `VolumeHUD.swift` 内的 `DisplayIdentifyOverlayController`（多屏/单屏识别卡）、`PeerLinkController.swift` 内的 `IncomingTrustPromptPanel` / `SwapBindingOverlayView`。
- **Windows 对称保留的纯 Win32 / Direct2D 辅助窗口（0% WinUI 3 依赖）**：
  1. **托盘宿主进程 `MiDisplay.exe` 持有**：`TrayIcon` + 原生 Win32 `HMENU` 右键菜单、`ScreenCalibrationOverlay`（L07 实屏光学标尺，`d2d1.dll`/`dwrite.dll` 保持 `DelayLoad`）、`CursorPortalOverlay`（K08 边缘辉光与拖拽徽章）、`AlphaDimmingOverlay`（D24 Tier 4 软件遮罩）；
  2. **GPUI 子进程 `MiDisplayUI.exe` 持有**：Win32 原生模态 `NativePrompt`（文本/密文输入与确认弹窗、`IFileOpenDialog` 目录选择、`GetSaveFileNameW` 日志导出）、`TransferCapsuleHud`（F08 并行文件传输胶囊）、剥离 `Ui::Brush` 后的纯 D2D `VolumeHud`（仅负责 L05 多屏/单屏 `DisplayIdentify` 识别卡与 S06 3 秒长按息屏倒计时环；常规亮度/音量 HUD 与通知横幅统一由 GPUI role `3` / role `16` 渲染）。

#### 1.2.3 必须死守的 `AGENTS.md` 与 `DESIGN.md` 红线

1. **macOS 红线**：`$0` 稳定签名优先级不变；**必须先独立签 `Contents/Resources/adb`，再以锚定 `subject.OU` 的 DR 签主包 `build/MiDisplay.app`**（严禁 `--deep` 叠加 `-r`，稳定签名下 `codesign -dr -` 严禁出现 `cdhash`）；保持纯 `swiftc` 无 Xcode 工程、`-target arm64-apple-macos13.0` + `x86_64-apple-macos13.0` Universal 双架构；完整支持应用内自动更新、`.pkg`、`./install.sh` 免卸载覆盖安装与退出屏幕恢复；**严禁恢复 `.github/workflows/macos-ci.yml` 或 `release.yml` 的自动触发**。
2. **Windows 红线**：全链路 MSVC **`/MD`** 动态 Release CRT（严禁 `+crt-static` `/MT`）；**`windows/service/`（`MiDisplayInputService.exe`）100% 零改动、绝不链接任何 Rust 库**；零 Defender 启发式误报（严禁 `cmd.exe /c`、`netsh.exe`、`schtasks.exe` 字符串拼接或释放临时脚本/裸 DLL）；托盘宿主进程闲置私有工作集严格 **`< 15 MiB`** 且零加载 `d3d11.dll` / `Microsoft.UI.Xaml.dll`（`TrayMemory.ps1` 门禁）。
3. **工程可执行文件名精准约定（消除历史命名歧义）**：
   - `windows/MonitorSwitch.vcxproj` 内部配置为 `<TargetName>MiDisplay</TargetName>`，因此 MSBuild 产出的**托盘宿主进程可执行文件实名为 `MiDisplay.exe`**（任务书与旧文档中俗称的托盘宿主 `MonitorSwitch.exe` 均指该 `MiDisplay.exe` 产物）；
   - GPUI 渲染子进程正式可执行文件统一命名为 **`MiDisplayUI.exe`**（替代 G3 试验期的 `MiDisplay-G3.exe` 与旧版 `MiDisplay.exe --ui` 分支）；
   - 系统级输入辅助服务保持 **`MiDisplayInputService.exe`** 不变。
4. **视觉与分支红线**：所有新增/调整 UI 元素遵循 `DESIGN.md` 单色极简与 Liquid Glass 规范（禁 `#0071E3`/`#007AFF` 饱和蓝，禁 Emoji）；**所有 Mission 仅在 `dev`（M0/M1）与 `feat/gpui-rust-core`（M2/M3-Mac/M3-Win/M4）推进，严禁触碰 `main` 分支，严禁打发布 Tag**。

---

### 1.3 合流后双端进程模型与静态库链接拓扑总图

```mermaid
flowchart TB
  subgraph MAC["macOS 单进程架构 (MiDisplay.app/Contents/MacOS/MiDisplay, Universal arm64 + x86_64, macOS 13.0+)"]
    MSWIFT["Swift Host 层 (纯 swiftc)\n• Core/* (58 files) + App/* 保留服务与原生小窗 (21 files)\n• GPUI/* 桥接层 (8 files: main/Displays/Management/Tools/Collaboration/Audio/Arrangement/Preferences)"]
    MBUNDLE["单一薄组合静态库 libmidisplay_mac.a\n(ui-gpui/mac-bundle, Rust 1.100.1, lto=thin, panic=unwind)"]
    MCORE["midisplay-ffi-c (rlib)\n86 md_* C ABI + bundled-aec3 (7 md_aec3_*) + bundled-opus (CELT)"]
    MGPUI["midisplay-gpui-probe (rlib)\ngpui = 0.3.0 + runtime_shaders + Metal Renderer\nmd_run / md_request / md_live_snapshot"]
    MSWIFT <-->|"进程内 C ABI & UTF-8 JSON (≤512 KiB)"| MBUNDLE
    MBUNDLE --> MCORE
    MBUNDLE --> MGPUI
  end

  subgraph WIN["Windows 三二进制隔离架构 (x86_64-pc-windows-msvc, MSVC /MD)"]
    WTRAY["托盘与设备状态宿主: MiDisplay.exe\n(MonitorSwitch.vcxproj, 纯 Win32, Idle Private WS < 15 MiB)\n• AppState + DdcMonitor + BleClient (CppWinRT) + Adb + PeerLink\n• SoftKvmEngine + ClipboardAndFileSync + AudioMixerEngine\n• 原生浮层: TrayIcon(HMENU) / ScreenCalibrationOverlay / CursorPortalOverlay / AlphaDimmingOverlay"]
    WLIBCORE["midisplay_core.lib\n(core-rs staticlib, /MD, bundled-aec3 + bundled-opus)"]
    WUI["唯一 GPUI 界面子进程: MiDisplayUI.exe\n(ui-gpui/windows, C++20 /MD /SUBSYSTEM:WINDOWS)\n• 模块化 JSON 桥接 + NativePrompt + TransferCapsuleHud + VolumeHud(识别卡/息屏环)"]
    WLIBGPUI["midisplay_gpui.lib + gpui.lib(RT_MANIFEST)\n(ui-gpui staticlib, Rust 1.100.1, D3D11 fxc.exe CSO)"]
    WSVC["系统输入服务: MiDisplayInputService.exe\n(windows/service, 纯 Win32 SYSTEM Pipe, 零改动/零 Rust)"]

    WTRAY --> WLIBCORE
    WUI --> WLIBGPUI
    WTRAY <-->|"WM_COPYDATA 同构 UTF-8 JSON\nGpuiSnapshotJsonId (0x47505501, ≤128 KiB)\nGpuiCommandJsonId (0x47505502, ≤4 KiB)\n+ WM_APP Ready/Present/Quit"| WUI
    WTRAY <-->|"Named Pipe (\\\\.\\pipe\\MiDisplayInputService_S*)"| WSVC
  end
```

---

### 1.4 Rust 工具链策略与多目标兼容性实测核查

| 核查项 | 本机与仓库现状实测结果 | 统一策略与后续 Mission 必做动作 |
| :--- | :--- | :--- |
| **本机已装 Rust 工具链** | `stable` = `rustc 1.94.0`（含 `aarch64-apple-darwin`, `x86_64-apple-darwin`）；**`1.100.1-aarch64-apple-darwin` 已安装**（含 `aarch64-apple-darwin`, `x86_64-pc-windows-msvc`，**尚未装 `x86_64-apple-darwin` std**） | M1 保持 `core-rs/rust-toolchain.toml` (`stable`) 原样合入 `dev`；**M2 启动时执行 `rustup target add x86_64-apple-darwin --toolchain 1.100.1-aarch64-apple-darwin`**，Mac 组合静态库 `ui-gpui/mac-bundle` 与 `ui-gpui` 统一固定 `channel = "1.100.1"`。 |
| **`core-rs` + `ui-gpui` 跨 Edition 联合编译** | `core-rs` 为 `edition = "2021"` (`rust-version = "1.81"`)，`ui-gpui` 为 `edition = "2024"`；本机实测 `cargo +1.100.1 metadata --offline` 在同级薄组合 workspace `ui-gpui/mac-bundle` 下同时解析 `aarch64-apple-darwin` 与 `x86_64-apple-darwin` 全部 655 个依赖包 **100% 离线通过** | **保持 `core-rs/` 与 `ui-gpui/` 各自独立 workspace 与 `Cargo.lock` 零污染**（Windows 托盘只编 `core-rs`，Windows UI 只编 `ui-gpui`）；仅在 `ui-gpui/mac-bundle/` 建立独立薄组合 `staticlib` workspace 聚合两者 `rlib`（§3.2）。 |
| **macOS Metal 着色器与无 `MetalToolchain` 主机兼容** | 本机实测 `xcrun -sdk macosx metal -v` 返回 `error: cannot execute tool 'metal' due to missing Metal Toolchain`；`gpui_platform_apple-0.3.0/build.rs` 在关闭 `runtime_shaders` 时强依赖 `xcrun metal` | **`ui-gpui/Cargo.toml` 必须保留 `gpui_platform` 的 `features = ["runtime_shaders", "font-kit"]`**，严禁盲目删除 `runtime_shaders` 导致无 `MetalToolchain` 环境构建中断（首启编译后 macOS 自动持久化缓存在 `~/Library/Caches/com.midisplay.app/com.apple.metal/`）。 |
| **macOS 13.0 (`x86_64` + `arm64`) 帧驱动兼容** | 审计 `gpui_platform_macos-0.3.0/src/display_link.rs` 确认：macOS 14+ 自动走视图级 `CADisplayLink`，**macOS 13.0 自动降级走静态注册表 `CVDisplayLink`**；配合 `MACOSX_DEPLOYMENT_TARGET=13.0` 与 `-target ${arch}-apple-macos13.0` 无高版本符号泄漏 | 构建脚本统一导出 `MACOSX_DEPLOYMENT_TARGET=13.0` 与 `CARGO_PROFILE_RELEASE_STRIP=none`（规避 macOS `lto="thin"` + `strip="debuginfo"` 触发 proc-macro `E0463`）。 |
| **Windows `x86_64-pc-windows-msvc` 着色器与清单** | `gpui_renderer_d3d11-0.3.0/build.rs` 在 Windows 上自动查找 Windows SDK `fxc.exe` 编译 8 组 HLSL `*_vs.cso` / `*_ps.cso`；`gpui-0.3.0/build.rs` 产出的 `gpui.lib` 实为 Win32 `RT_MANIFEST #1` 资源对象而非 COFF 静态库 | 云端 `windows-2022` 安装 `rustup` `1.100.1` (`x86_64-pc-windows-msvc`)；链接 `MiDisplayUI.exe` 时沿用 `ui-gpui/windows/build.ps1` 的 JSON 构建日志解析逻辑，以 `/MANIFEST:NO <out_dir>\gpui.lib` 注入清单并强制 `/MD` + `/SUBSYSTEM:WINDOWS`。 |

#### 全局流水线分支推进拓扑

- **M0（本规格书）** → 合入 `dev`
- **M1（`rust-core-land-dev`）** → 基于最新 `dev` 合入 `feat/rust-core` (`d4711cb`)、完成 §2 修复与许可同步、Mac + 云端 `windows-2022` 验绿 → 合入 `dev` 并 `git push origin dev`
- **M2（`gpui-core-bootstrap`）** → 基于 M1 后的 `dev` 创建/推进 `feat/gpui-rust-core`，合入 `codex/gpui-ui` (`250efde`)，落地 §3 五文件合并、Mac 单一组合 `libmidisplay_mac.a` 与 Windows 同构 JSON `WM_COPYDATA` 骨架 → 合入 `feat/gpui-rust-core`
- **M3-Mac（`mac-gpui-core`）** → 在 `feat/gpui-rust-core` 落地 §4 G9 三大问题根治、`rust-core` 状态透出、旧 SwiftUI 退役与 Universal 正式构建接入 → 合入 `feat/gpui-rust-core`
- **M3-Win（`win-gpui-parity`）** → 在 `feat/gpui-rust-core` 按 4 个 Wave 落地 §5 G4–G8 全量对齐、旧 WinUI 3 退役与云端 `windows-2022` 打包验绿 → 合入 `feat/gpui-rust-core`
- **M4（`dual-platform-gate`）** → 异构 L4 终审、许可收口、双端正式出包与报告落盘 → **止步于 `feat/gpui-rust-core`**，交付用户执行 §7 **M5 双机真机联调**。

---

## 第 2 章：M1（`rust-core-land-dev`）精确审计与合入清单（`§M1`）

### 2.1 `feat/rust-core`（`d4711cb`，Phase 3.5）源码级审计结论与必修项

对 `core-rs/` 全部 10 个 crates、`third_party/{webrtc_aec3,libopus}` 及双端桥接层的源码审计确认：`CoreRuntime` 内部双锁层级（`inner` 严格先于 `input`，FFI 回调在锁外触发）与音频实时线程无锁 CAS（`RtEndpointSlot::try_enter_rt` 零 `Mutex`、零系统调用）设计健康；**但发现以下 5 项必须在 M1 合入 `dev` 前一并修复的真实隐患**：

#### `[M1-FIX-1]`（P0 必修）macOS 休眠唤醒后单调时钟域分裂导致防卡键看门狗与 Agent 租约失效

- **问题根因**：
  - `core-rs/crates/midisplay-ffi-c/src/os_clock.rs:92`（`OsMonotonicClock`）、`macos/Sources/Core/Audio/RustAudioSyncBridge.swift:96`（`RustAudioSyncRuntime.currentMonoMicros()`）、`AudioUdpMediaEngine.swift:217` 与 `PeerClockSync.swift:57` 全部使用 **`mach_continuous_time()`**（系统休眠期间持续累加）。
  - 但 **`macos/Sources/Core/Synergy/RustSynergyBridge.swift:1850`**（`RustSynergyBridge.currentMonotonicUs()`）与 **`macos/Sources/Core/Synergy/RustClipboardFileBridge.swift:996`**（`RustClipboardFileBridge.currentMonotonicUs()`）误用了 **`clock_gettime_nsec_np(CLOCK_UPTIME_RAW)`**（等价 `mach_absolute_time()`，系统休眠期间冻结停表）。
  - 一旦 Mac 休眠 `Δ_sleep`（如 10 分钟），`CoreRuntime` 内部签发的时间戳与 HID 事件时间戳处于 `T + Δ_sleep`，而 `RustSynergyBridge.tick()` / `ingestRemoteBatch()` 与 `RustClipboardFileBridge` 默认传入的 `nowMonoUs` 仍停在 `T`，导致 **1,500 ms 防卡键释放看门狗**与 **5,000 ms AI Agent 租约过期自动回收**在长达 `Δ_sleep` 的窗口内无法触发。
- **精确修复方案**：
  - 将 `RustSynergyBridge.currentMonotonicUs()` 与 `RustClipboardFileBridge.currentMonotonicUs()` 统一改为与 `RustAudioSyncRuntime.currentMonoMicros()` 完全一致的 `mach_continuous_time()` + `mach_timebase_info` 实现（禁止再用 `CLOCK_UPTIME_RAW`）。
  - 在 `macos/Tests/RustCoreSmokeTests.swift` 新增单测断言：`abs(Int64(RustSynergyBridge.currentMonotonicUs()) - Int64(RustAudioSyncRuntime.currentMonoMicros())) < 10_000` 且 `RustClipboardFileBridge.currentMonotonicUs()` 同源。

#### `[M1-FIX-2]`（P1 必修）Phase 3.5 新增 15 个 FFI 导出函数补齐 Panic 防火墙 + `MdV2Batch`/`MdV2Record` 补齐 ABI 静态尺寸断言

- **问题根因**：
  1. `core-rs/crates/midisplay-ffi-c/src/media.rs` 中的 `md_media_next_sequence`（L10）、`md_media_destroy`（L73）、`md_media_clock_destroy`（L145）以及 `core-rs/crates/midisplay-ffi-c/src/native_state.rs` 中的全部 12 个导出函数（L5–107）未包裹 `catch_unwind`（违反 `ABI_NOTES.md:47`「任何跨越 `extern "C"` 的 panic 均为 UB」铁律，尤其 `drop(Box::from_raw(...))` 析构路径）。
  2. `core-rs/crates/midisplay-ffi-c/src/lib.rs:3274-3291` 新增的 `#[repr(C)] pub struct MdV2Record`（16B）与 `MdV2Batch`（32B，注意 `count: u16` 后含 4 字节对齐填充）未显式列入 `core-rs/cbindgen.toml` 的 `[export] include`，也缺少 `midisplay-ffi-c/build.rs` 中的 C11 `_Static_assert` / C++ `static_assert`。
- **精确修复方案**：
  - 为上述 15 个 `extern "C"` 函数补齐 `std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| ...))` 守卫（销毁类函数遇 panic 安全吃掉不跨越 FFI，数值返回类返回安全错误码/`0`）；
  - 在 `core-rs/cbindgen.toml` 的 `[export] include` 数组追加 `"MdV2Record"`、`"MdV2Batch"`；
  - 在 `core-rs/crates/midisplay-ffi-c/build.rs` 的静态断言块追加 `sizeof(MdV2Record) == 16` 与 `sizeof(MdV2Batch) == 32`，并在 Rust 侧 `types.rs` / `lib.rs` 增加 `const _: () = assert!(core::mem::size_of::<MdV2Batch>() == 32);`；
  - 执行 `MIDISPLAY_UPDATE_HEADER=1 cargo test -p midisplay-ffi-c` 重新生成并提交零漂移的 `core-rs/include/midisplay_core.h`。

#### `[M1-FIX-3]`（P1 必修）macOS `AudioUdpMediaEngine.swift` 媒体密钥建链失败闭锁与未协商 `MDA2` 鉴权丢包计数对齐 Windows

- **问题根因**：
  - 在 `macos/Sources/Core/Audio/AudioUdpMediaEngine.swift:906-910` 中，当对端宣告 `mda2-aead-v1:` 但 `RustMediaSession`（`md_media_create`）因异常公钥/盐冲突返回 `nil` 时，`registerPeerSession` 在更新 `peersByShortId[session.hostShortId]` 之前直接 `throw`，导致该对端连 `MDA1` 麦克风语音也一并中断，且未清理旧的 `secureMedia[session.hostId]`。而 Windows `windows/AudioMixerEngine.cpp:8311-8316` 采用「保留 `entry`（麦克风继续可用）+ 置 `entry.secureMedia = true` 且 `entry.media = nullptr`（系统音频 fail-closed 拒收）」的正确策略。
  - 同时 `AudioUdpMediaEngine.swift:1435` 收到未协商对端发来的 `MDA2` 包时直接 `return` 未递增 `droppedAuthFailures`（Windows 在 `AudioMixerEngine.cpp:5970` 递增 `diagRxAuthDrops`）。
- **精确修复方案**：
  - 对齐 `AudioUdpMediaEngine.swift:906-915` 与 `1435` 至 Windows 同款 fail-closed 语义：`RustMediaSession` 失败时移除旧 `secureMedia[hostId]`、记录该 `hostId` 处于 `secureSystemMediaRequiredButFailed` 集合（拒收该 `hostId` 系统音频帧但正常写入 `peersByShortId` 保留 `MDA1` 麦克风），并在收到无有效 `RustMediaSession` 的 `MDA2` 包时递增 `droppedAuthFailures += 1`。
  - 顺手在 `macos/Sources/Core/Audio/RustAudioSyncBridge.swift:26` 的 `AudioEngineBackend.resolve` 中将 `"0"`、`"false"`、`"off"` 加入 `.legacy` 匹配分支，消除与 Windows `RustAudioSyncBridge.h:119` 的环境变量解析差异。

#### `[M1-FIX-4]`（P2 必修）清理 Windows 失效宏 `MIDISPLAY_DISABLE_RUST_CLIPBOARD_BRIDGE` 并加固 `RustClipboardFileBridge.h` 线程安全

- **问题根因**：`d4711cb` 已在 `windows/ClipboardAndFileSync.h` 与 `windows/ClipboardSyncProtocol.h` 无条件直接调用 `md_transfer_step` / `md_transfer_accept_chunk` / `md_transfer_validate_end`，使遗留的 11 处 `#ifndef MIDISPLAY_DISABLE_RUST_CLIPBOARD_BRIDGE` 无法再在不链接 `midisplay_core.lib` 时独立编译；且 `windows/RustClipboardFileBridge.h` 缺少自身互斥锁（依赖外部 `rustBridgeMutex`）。
- **精确修复方案**：移除 `windows/ClipboardAndFileSync.h/.cpp` 中残缺的 `MIDISPLAY_DISABLE_RUST_CLIPBOARD_BRIDGE` 条件宏（运行时回退统一由 `MIDISPLAY_TRANSFER_ENGINE=legacy` 控制）；在 `windows/RustClipboardFileBridge.h` 内为 `m_handle` 增加 `mutable std::mutex m_mutex` 内部串行化保护。

#### `[M1-FIX-5]`（P2 必修）Windows `Debug|x64` CRT `/MD` 一致性防护与遗留脚本 `scripts/build-aec3-macos.sh` 清理

- **问题根因**：
  1. `scripts/build-rust-core-windows.ps1` 固定以 `--release` 编译 `midisplay_core.lib`（其中 `midisplay_aec3.cc` 使用 `/MD`、`_ITERATOR_DEBUG_LEVEL=0`），而 `windows/MonitorSwitch.vcxproj` 的 `Debug|x64` 使用 `MultiThreadedDebugDLL`（`/MDd`、`_ITERATOR_DEBUG_LEVEL=2`），若有人执行 `./windows/build.ps1 -Configuration Debug` 会因 `AEC3_LINK_ANCHOR` 强拉 `midisplay_aec3.o` 触发 `LNK2038` STL 迭代器级别冲突。
  2. `scripts/build-aec3-macos.sh` 仍残留在仓库中但已无任何脚本调用（所有 `md_aec3_*` 均由 `libmidisplay_core.a` 内置 `bundled-aec3` 提供）。
- **精确修复方案**：
  - 删除孤立脚本 `scripts/build-aec3-macos.sh`；
  - 在 `windows/build.ps1` 中当 `$Configuration -eq "Debug"` 且未传 `-SkipRustCore` 时，明确报错提示或由 `scripts/build-rust-core-windows.ps1` 仅支持与 `/MD` 匹配的构建（**严禁改动 `Release|x64` 的 `/MD` 配置**）。
  - 在 `.github/workflows/release-windows.yml` 的单元测试步骤中，除现有 4 个 `.vcxproj` 测试外，增加用 MSVC `cl.exe /std:c++20 /EHsc /utf-8 /MD /O2` 编译并运行 `windows/tests/RustClipboardFileBridgeTests.cpp` 与 `windows/tests/RustSynergyBridgeTests.cpp`（链接 `midisplay_core.lib ws2_32.lib bcrypt.lib userenv.lib ntdll.lib advapi32.lib`），补齐 `_MSC_VER` / `_WIN32` 分支在真机 MSVC 下的自动化单测覆盖！

---

### 2.2 M1 开源许可与 `MITNC-1.0` 合规补齐精确清单

合并 `feat/rust-core` 到基于 `dev` 的 `_mission` 分支后，按以下清单逐项落实（**严禁触碰 `windows/service/` 目录下的任何文件**——`dev` 上的 `windows/service/MiDisplayInputService.rc` 已是最新 `MITNC-1.0` 版权声明且无冲突）：

1. **保留 `dev` 版本文件（核验无回退）**：
   - `LICENSE`（88 行 `MITNC-1.0` / `LicenseRef-MITNC-1.0`）
   - `README.md`、`README.en.md`
   - `windows/MonitorSwitch.rc`（L25 `MITNC-1.0` 版权串）
   - `windows/service/MiDisplayInputService.rc`（保持 `dev` 现态，零修改）
   - `windows/package.ps1`（保留 `Copy-Item` 拷贝 `LICENSE` 与 `THIRD_PARTY_LICENSES.md` 到 `$stageDir`）
2. **`core-rs` Cargo 清单与 `cargo-deny` 同步**：
   - `core-rs/Cargo.toml` 的 `[workspace.package]` 段新增：
     ```toml
     license-file = "../LICENSE"
     ```
     *(铁律：Cargo 不接受非标准 SPDX 字面量，**严禁写 `license = "MITNC-1.0"` 或 `license = "LicenseRef-MITNC-1.0"`**！)*
   - `core-rs/crates/{midisplay-proto,midisplay-crypto,midisplay-clock,midisplay-net,midisplay-audio,midisplay-display-sync,midisplay-synergy,midisplay-runtime,midisplay-ffi-c,midisplay-sim}/Cargo.toml` 共 **10 个子 crate** 的 `[package]` 段统一新增：
     ```toml
     license-file.workspace = true
     ```
   - `core-rs/deny.toml` 的 `[licenses]` 段新增私有工作区豁免（防止 `cargo-deny` 因工作区内部 `publish = false` crate 使用 `MITNC-1.0` 而报错，外部依赖白名单保持原样严格校验）：
     ```toml
     [licenses.private]
     ignore = true
     ```
3. **`THIRD_PARTY_LICENSES.md` 与 macOS `.app` 随包许可分发**：
   - 在根目录 `THIRD_PARTY_LICENSES.md` 的 `## 2. Bundled Third-Party Components` 下追加：
     1) **Opus Low-Latency Audio Codec Subset (`third_party/libopus`)**：完整转录 `third_party/libopus/LICENSE` 的 **BSD 3-Clause License** 版权头（`Copyright 2001-2023 Xiph.Org, Skype Limited, Octasic, Jean-Marc Valin, Timothy B. Terriberry, CSIRO, Gregory Maxwell, Mark Borgerding, Erik de Castro Lopo, Mozilla, Amazon`）与 IETF 专利许可 URL，并注明裁剪自 `v1.5.2`（`ddbe4838`）纯 C99 48kHz 5ms CELT 子集；
     2) **Rust Core Static Dependencies (`core-rs`)**：登记静态链接的 OSI 兼容许可簇（`MIT` / `Apache-2.0` / `BSD-3-Clause` / `BSD-2-Clause` / `ISC` / `CC0-1.0` / `Unicode-DFS-2016`）。
   - 在根目录 `build.sh` 资源打包段新增将 `LICENSE` 与 `THIRD_PARTY_LICENSES.md` 拷入 `"$APP/Contents/Resources/"`，满足 `libopus` 与 `webrtc_aec3` BSD-3-Clause 二进制分发条款（签名步骤位于资源拷贝之后，会被主包 CodeResources 自动封签保护）。

---

### 2.3 M1 本地 Mac 与云端 `windows-2022` CI 精确验证门禁

M1 合入 `dev` 前必须**真实逐条执行并全绿**：

1. **Mac 本机全量测试与构建验签（8 条全绿）**：
   ```bash
   (cd core-rs && cargo test --workspace --locked --features bundled-aec3,bundled-opus)
   ./test.sh
   ./scripts/test-windows-portable-macos.sh
   ./scripts/test-rust-interop.sh
   ./build.sh
   lipo -archs build/MiDisplay.app/Contents/MacOS/MiDisplay   # 必须输出包含 x86_64 与 arm64
   codesign --verify --deep --strict build/MiDisplay.app
   codesign -dr - build/MiDisplay.app                         # 稳定证书下必须含 subject.OU 且不含 cdhash
   ```
2. **云端 `windows-2022` 真实 MSVC `/MD` + 驻留内存门禁（先推临时分支验绿，严禁未验绿先污染 `origin/dev`）**：
   ```bash
   git push -f origin HEAD:refs/heads/ci/m1-rust-core-verify
   gh workflow run release-windows.yml -R mokeryes/MiDisplay --ref ci/m1-rust-core-verify
   # 获取最新 run-id 后阻塞等待完成：
   gh run watch <run-id> -R mokeryes/MiDisplay --exit-status
   # 全绿（含 build-apk + windows-2022 MSVC /MD 编译 + 单测 + TrayMemory.ps1 < 15 MiB + InstallerSmoke.ps1）后清理远端临时分支：
   git push origin --delete ci/m1-rust-core-verify
   ```
3. **串行网关合入 `dev` 并同步 `origin/dev`**：
   ```bash
   "$HOME/.gemini/config/skills/herdr-workflow/scripts/herdr-mission-land.sh" \
     --mission "$HERDR_MISSION_ID" --into dev --merge-style no-ff \
     --verify-cmd "(cd core-rs && cargo test --workspace --locked --features bundled-aec3,bundled-opus) && ./test.sh && ./scripts/test-windows-portable-macos.sh && ./scripts/test-rust-interop.sh"
   git push origin dev
   ```

---

## 第 3 章：M2（`gpui-core-bootstrap`）双端合流底座精确设计（`§M2`）

### 3.1 5 个三方重叠文件的逐块合并裁决方案

M2 基于已合入 M1 的最新 `dev` 创建/推进 `feat/gpui-rust-core`，执行 `git merge --no-commit codex/gpui-ui`（`250efde`）时，**严格按以下裁决合并唯一重叠的 5 个文件**（严禁丢失任何一侧逻辑）：

#### 1. `macos/Sources/App/ClipboardSyncController.swift`
- **两侧改动点**：
  - `dev`（来自 `feat/rust-core`）：持有 `let rustBridge: RustClipboardFileBridge?`、`@Published private(set) var transferEngineBackend`、`negotiatedTransferProtocol`、`setTransferEngineV3Enabled(_:)`、`negotiatePeerTransferProtocol(peerCapabilities:)`、`cancelTransfer` 同步通知 `rustBridge`、`onArmedRemoteFileIndexChanged` 镜像到 `mirrorRemoteFileIndexToRust`、断连清理 `rustBridge`、传输状态镜像 `mirrorTransferSummaryToRust` / `removeTransferSummaryFromRust`。
  - `codex/gpui-ui`：
    1) `wireEngineCallbacks()` 中 `onApplyRemoteText` 追加 `#if GPUI_G3 self?.receivedContent?(text, nil) #endif`，`onApplyRemoteImage` 追加 `#if GPUI_G3 self?.receivedContent?(nil, pngData) #endif`；
    2) `wireCapsuleCallbacks()` 中 `capsuleController.onOpenPanel` 增加 `#if GPUI_G3 send(12, 6); send(2) #else MenuBarController.shared?.openMainPanel() #endif`；
    3) 新增 `#if GPUI_G3 var receivedContent: ((String?, Data?) -> Void)?; func copyReceived(_ text: String?, _ png: Data?) { ... } #endif`。
- **合并裁决**：**全量并存**。在 `wireEngineCallbacks()` 中同时保留 `onApplyRemoteText` / `onApplyRemoteImage` 的 `receivedContent` 回调与 `onArmedRemoteFileIndexChanged` 的 `mirrorRemoteFileIndexToRust(index)` 调用（注：M2 阶段保留 `#if GPUI_G3` 以便新旧编译脚本均可验证；M3-Mac 退役 `MenuBarController.swift` 时去掉 `#if GPUI_G3` 条件框使 GPUI 路径成为唯一无条件路径）。

#### 2. `macos/Sources/App/ExternalDisplayController.swift`
- **两侧改动点**：
  - `dev`（来自 `feat/rust-core`，L1077）：新增 `var canExecuteRelayInputSwitch: Bool { ddcQueue != nil }`。
  - `codex/gpui-ui`（文件末尾 L1127）：新增 `#if GPUI_G3 extension ExternalDisplayController { func gpuiRead(_ opcode: UInt8) async -> (raw: UInt16, percent: Int)? { ... } } #endif`。
- **合并裁决**：两处相隔 50 行完全正交，**全量保留**（M3-Mac 移除 `#if GPUI_G3` 包裹即可）。

#### 3. `macos/Sources/App/ScreenCalibrationController.swift`（关键状态机交汇点！）
- **两侧改动点**：
  - `dev`（来自 `feat/rust-core`）：注入 `weak var synergyBridge: RustSynergyBridge?` + `private var lastSyncedRustDeltaMm: Double = 0.0`；在本地/远端启动校准时调 `syncRustCalibrationStart(driverHostId:nowMs:)`；拖拽位移变化 `>= 0.5mm` 时调 `bridge.calibration(.adjustOffset(deltaMm: deltaDiff))`；提交完成时调 `syncRustCalibrationConfirm(nowMs:)` 并传 `teardownCalibrationSession(..., skipRustCancel: true)`；非提交退出时在 `teardownCalibrationSession` 内按 `logReason` 自动调 `syncRustCalibrationCancel(reason:nowMs:)`。
  - `codex/gpui-ui`：新增整轮校准事务基线快照与回滚机制（`initialLayout`、`initialOrigins`、`initialCursor`、`captureBaseline()`、`baselineIsCurrent()`、`reportLayoutFailure()`、`restoreDraftOrigin(broadcast:)`）；`handleSingleEscapeExit()` 在 `GPUI_G3` 下由旧版「提交」改为 `abortCalibration(reason: "abort_safety", notifyPeer: true)` 整轮回滚；`commitAndFinishCalibration` 增加 `baselineIsCurrent()` 与 `CGDisplayBounds` 落盘读回确认（失败则调 `abortCalibration` 并 `return`）；`abortCalibration` 与远端 `!isNormalCommit` 退出时执行 `restoreDraftOrigin`。
- **精确合并裁决（4 处交汇锚点必须严格对齐）**：
  1. **属性声明区（L38–99）**：同时保留 `weak var synergyBridge: RustSynergyBridge?`、`private var lastSyncedRustDeltaMm: Double = 0.0` 与 `initialLayout` / `initialOrigins` / `initialCursor` / `captureBaseline()` / `baselineIsCurrent()` / `reportLayoutFailure()` / `restoreDraftOrigin(broadcast:)`。
  2. **本地启动 `startCalibration` 与对端同步进入 `handlePeerCalibrationStateSync`**：在 `lastCommittedLayout = effectiveCurrentLayout()` 紧后调用 `captureBaseline()`；在 `renderOverlayNow(...)` 紧后调用 `syncRustCalibrationStart(driverHostId: activeDriverHostId, nowMs: ...)`。
  3. **提交完成 `commitAndFinishCalibration`**：保留 `baselineIsCurrent()` 与 `CGDisplayBounds` 读回校验——当校验失败触发 `abortCalibration(reason: "abort_safety", notifyPeer: true); return` 时，必须在 `syncRustCalibrationConfirm` **之前**返回，让 `abortCalibration` 内部经 `teardownCalibrationSession(..., skipRustCancel: false)` 自动向 `RustSynergyBridge` 发送 `.cancel(reason: .abortSafety)`；仅当系统落盘校验全部通过后，最后执行：
     ```swift
     syncRustCalibrationConfirm(nowMs: peerLink.canonicalNowMs())
     teardownCalibrationSession(logReason: logReason, preserveKvmSession: true, skipRustCancel: true)
     ```
  4. **会话销毁 `teardownCalibrationSession(logReason:preserveKvmSession:skipRustCancel: Bool = false)`**：同时清理 `initialLayout = nil; initialOrigins.removeAll(); initialCursor = nil` 并在 `if !skipRustCancel` 分支调用 `syncRustCalibrationCancel(...)`。

#### 4. `windows/AppState.cpp`
- **两侧改动点**：
  - `dev`（来自 `feat/rust-core`）：共 15 处区块（`RustAudioSyncBridge.h`、`m_kvmEngineV3Enabled`、`RefreshDdcDisplayKeyMap`、`SetKvmEngineV3Enabled`、`SyncRustDisplaySyncDiagnostics`、`controlSessionReplaced` 重发 0x40 握手、`UpdateMediaClock`、`StartSoftKvm` DDC 回调、早期 `0x40` 缓存重放与 `MaybeSelfHealMissingPeerAudioSession` 等）。
  - `codex/gpui-ui`：**仅在 `AppState::Snapshot()`（约 L1024）新增 4 行**：
    ```cpp
    #ifdef MIDISPLAY_GPUI_G3
            snap.monitors[i].liveLight = static_cast<int>(std::lround(mon->backlight));
            snap.monitors[i].liveInput = mon->currentSource.value_or(-1);
    #endif
    ```
- **合并裁决**：行号完全不重叠，**100% 保留 `feat/rust-core` 全部 15 处改动 + `AppState::Snapshot()` 内的 `liveLight`/`liveInput` 赋值**（可去掉 `#ifdef MIDISPLAY_GPUI_G3` 或在 M3-Win 清理旧二进制 `TrayProtocol::Snapshot` 时一并收口）。

#### 5. `windows/build.ps1`
- **两侧改动点**：`feat/rust-core` 新增 `[switch]$SkipRustCore` 与调用 `..\scripts\build-rust-core-windows.ps1`；`codex/gpui-ui` 新增 `[ValidatePattern('^10[.]0[.][0-9]+[.]0$')][string]$SdkVersion` 与 `$sdkArgs` 透传给两次 `& $msbuild`。
- **精确合并后代码契约**：
  ```powershell
  param(
      [ValidateSet("Debug", "Release")]
      [string]$Configuration = "Release",
      [ValidateSet("x64")]
      [string]$Platform = "x64",
      [ValidatePattern('^10[.]0[.][0-9]+[.]0$')]
      [string]$SdkVersion,
      [switch]$SkipRustCore
  )
  # ... 环境清理后先编 Rust core（除非 -SkipRustCore），再用 $sdkArgs 调 MSBuild 编译 MonitorSwitch.vcxproj 与 MiDisplayInputService.vcxproj
  ```

---

### 3.2 macOS 单一薄组合 `staticlib` 详细方案（消除双 Rust `staticlib` 符号冲突）

#### 3.2.1 为什么绝不能直接同时链接 `libmidisplay_core.a` 与 `libmidisplay_gpui.a`
两个独立 Cargo `staticlib` 各自打包了一份完整的 `libstd`、`libcore`、`liballoc` 与 unwind 运行时（`__rust_alloc`、`__rust_dealloc`、`rust_eh_personality`、`rust_begin_unwind`），在同一 Mach-O 可执行文件（`MiDisplay`）中由 `ld` 链接会触发重复符号冲突或跨工具链 ABI 混杂；同时必须彻底废弃旧版 `build/aec3/libmidisplay_aec3_*.a`，避免与 `core-rs` 的 `bundled-aec3` 产生 `md_aec3_*` ODR 冲突。

#### 3.2.2 目录拓扑与零污染 Workspace 设计
新建薄组合静态库目录 **`ui-gpui/mac-bundle/`**（并在 `ui-gpui/Cargo.toml` 的 `[workspace]` 下加一行 `exclude = ["mac-bundle"]`）：
- **优势 1（双端零耦合）**：`core-rs/Cargo.toml` + `core-rs/Cargo.lock` 与 `ui-gpui/Cargo.lock` 均保持独立不耦合——Windows 托盘 `MiDisplay.exe` 只编 `core-rs`（不拉入 600+ 个 GPUI 图形依赖），Windows `MiDisplayUI.exe` 只编 `ui-gpui`（不重复编译 C++ `webrtc_aec3` / C99 `libopus` / 密码学栈）。
- **优势 2（100% 离线可锁定）**：已在 Mac 本机用 Cargo `1.100.1` 实测验证，`ui-gpui/mac-bundle` 以 `path` 依赖 `../../core-rs/crates/midisplay-ffi-c`（`rlib`）与 `..`（`midisplay-gpui-probe` `rlib`）时，全部 655 个依赖包在本地缓存中离线解析 `aarch64-apple-darwin` 与 `x86_64-apple-darwin` 100% 通过。生成 `ui-gpui/mac-bundle/Cargo.lock` 时，**先复制 `ui-gpui/Cargo.lock` 为初始基底**再执行 `cargo generate-lockfile --offline`，确保所有 GPUI 依赖精确锁死在同一小版本。

1. **`ui-gpui/mac-bundle/rust-toolchain.toml`**：
   ```toml
   [toolchain]
   channel = "1.100.1"
   profile = "minimal"
   targets = ["aarch64-apple-darwin", "x86_64-apple-darwin"]
   ```
2. **`ui-gpui/mac-bundle/Cargo.toml`**：
   ```toml
   [workspace]
   resolver = "3"

   [package]
   name = "midisplay-mac-bundle"
   version = "0.1.0"
   edition = "2024"
   publish = false
   license-file = "../../LICENSE"

   [lib]
   name = "midisplay_mac"
   crate-type = ["staticlib"]

   [features]
   default = ["bundled-aec3", "bundled-opus"]
   bundled-aec3 = ["midisplay-ffi-c/bundled-aec3"]
   bundled-opus = ["midisplay-ffi-c/bundled-opus"]
   snapshots = ["midisplay-gpui-probe/snapshots"]

   [dependencies]
   midisplay-ffi-c = { path = "../../core-rs/crates/midisplay-ffi-c", default-features = false }
   midisplay-gpui-probe = { path = ".." }

   [profile.release]
   opt-level = 3
   lto = "thin"
   codegen-units = 1
   panic = "unwind"
   strip = "none"
   ```
3. **`ui-gpui/mac-bundle/src/lib.rs`（`extern crate` + `#[used]` 全量 97 个外部可见 C ABI 符号防裁剪锚点）**：
   - 显式 `pub extern crate midisplay_core;` 与 `pub extern crate midisplay_gpui;`；
   - 定义 `#[used] static KEEP_MAC_FFI_SYMBOLS: &[usize] = &[ ... ];` 将下列 **97 个对 Swift 宿主公开导出的 C ABI 符号**全部强引用锚定，彻底杜绝 `-dead_strip` / ThinLTO / `ar` 裁剪任何未在当前单文件直接引用的符号：
     - **`midisplay-ffi-c` 全部 86 个 `md_*` 符号**：
       - 生命周期与快照（8）：`md_core_abi_version`, `md_core_create`, `md_core_shutdown`, `md_core_destroy`, `md_core_read_snapshot_pod`, `md_core_read_snapshot_json`, `md_core_free_slice`, `md_core_dispatch_intent`
       - 音频 RT、校准与编解码（22）：`md_audio_register_local_endpoint`, `md_audio_update_endpoint_latency`, `md_audio_push_sys_capture_f32`, `md_audio_push_mic_capture_f32`, `md_audio_render_mix_f32`, `md_audio_set_endpoint_user_offset_us`, `md_audio_set_route_gain`, `md_audio_set_sync_group`, `md_audio_pump_local_capture`, `md_audio_ingest_remote_packet`, `md_audio_start_chirp_calibration`, `md_audio_feed_calibration_capture`, `md_audio_poll_calibration_result`, `md_audio_bundled_aec3_enabled`, `md_audio_bundled_opus_enabled`, `md_audio_set_opus_fallback_enabled`, `md_audio_report_peer_net_feedback`, `md_audio_pump_local_capture_packets`, `md_audio_pump_local_capture_fanout`, `md_audio_pump_local_capture_packets_fanout`, `md_clock_now_unified_us`, `md_clock_feed_probe`
       - 时钟与旧版 `MDA1` 鉴权（2）：`md_clock_encode_mdc1_probe`, `md_crypto_compute_mda1_tag64`
       - Phase 3.5 媒体加密与时钟通道（8）：`md_media_next_sequence`, `md_media_public_key`, `md_media_create`, `md_media_destroy`, `md_media_packet`, `md_media_clock_create`, `md_media_clock_destroy`, `md_media_receive`
       - 剪贴板、拖拽、DRR、路径安全与 Phase 3.5 文件分块/状态机（21）：`md_transfer_set_v3_enabled`, `md_transfer_is_v3_enabled`, `md_transfer_negotiate_protocol`, `md_clipboard_observe_local_json`, `md_clipboard_ingest_remote_json`, `md_clipboard_clear_remote_file_index`, `md_clipboard_validate_file_token`, `md_drag_authorize_outbound_json`, `md_drag_validate_and_consume_token`, `md_drag_revoke`, `md_transfer_upsert_summary`, `md_transfer_remove_summary`, `md_transfer_drr_enqueue`, `md_transfer_drr_dequeue`, `md_transfer_drr_cancel_flow`, `md_path_sanitize_relative`, `md_path_commit_staging_no_overwrite`, `md_file_chunk_v3`, `md_transfer_step`, `md_transfer_validate_end`, `md_transfer_accept_chunk`
       - 对称 KVM、Phase 3.5 仲裁纯函数、DisplaySync 与 AgentGate（25）：`md_kvm_on_local_hid_event`, `md_kvm_pop_inject_batch`, `md_kvm_set_engine_v3_enabled`, `md_kvm_register_peer`, `md_kvm_unregister_peer`, `md_kvm_update_peer_rtt`, `md_kvm_ingest_remote_batch`, `md_kvm_ingest_mdk1`, `md_kvm_tick`, `md_kvm_hid_map_lookup_json`, `md_kvm_decode_v2`, `md_kvm_precedence`, `md_kvm_effective_time`, `md_kvm_idle`, `md_kvm_lease`, `md_kvm_race_us`, `md_kvm_hold_us`, `md_kvm_source_active`, `md_kvm_ready`, `md_kvm_key`, `md_display_command_json`, `md_agent_notify_sensitive_boundary`, `md_agent_submit_input`, `md_agent_export_audit_jsonl`, `md_agent_verify_audit_jsonl`
     - **`bundled-aec3` 全部 7 个对宿主公开的 C 符号**（供 `AcousticEchoCanceller.swift` 直接调用）：
       `md_aec3_create`, `md_aec3_destroy`, `md_aec3_reset`, `md_aec3_set_stream_delay_ms`, `md_aec3_analyze_render`, `md_aec3_process_capture`, `md_aec3_get_metrics`
       *(注：`bundled-opus` 的 12 个 `md_opus_*` 符号在 Clang 下以 `-fvisibility=hidden` 编译并在 `libmidisplay_mac.a` 内部由 `midisplay-audio` 直接静态绑定，无需向 Swift 暴露)*
     - **`midisplay-gpui-probe` 全部 4 个 macOS C 符号**：
       `md_run`, `md_request`, `md_live_snapshot`, `md_name`
4. **构建与 `nm` 自动门禁脚本 `scripts/build-rust-mac-bundle.sh`**：
   - 自动设置 `export MACOSX_DEPLOYMENT_TARGET=13.0`、`export CARGO_PROFILE_RELEASE_STRIP=none` 与 `1.100.1` 工具链路径；
   - 若请求架构含 `x86_64` 且 `rustup target list --installed --toolchain 1.100.1-aarch64-apple-darwin` 未包含 `x86_64-apple-darwin`，提示或自动执行 `rustup target add x86_64-apple-darwin --toolchain 1.100.1-aarch64-apple-darwin`；
   - 按 `ARCHS`（默认 `arm64 x86_64`）编译 `ui-gpui/mac-bundle`（`--locked --release`），`lipo -create` 输出 `build/rust-mac/libmidisplay_mac.a`；
   - **内置 `nm` 强校验**：对每个目标架构执行 `nm -gU -arch "$arch" build/rust-mac/libmidisplay_mac.a`，断言 `_md_core_create`、`_md_media_create`、`_md_file_chunk_v3`、`_md_kvm_decode_v2`、`_md_aec3_create`、`_md_run`、`_md_request`、`_md_live_snapshot` 等全部 **97 个符号 100% 存在**，缺任何一个立即 `exit 1`！
   - 同步更新 `ui-gpui/macos/g4.sh`：移除 `build/aec3/libmidisplay_aec3_arm64.a` 检查与 `-L build/aec3 -lmidisplay_aec3_arm64`，改为调用 `scripts/build-rust-mac-bundle.sh arm64` 并链接 `build/rust-mac/libmidisplay_mac.a` + `-I core-rs/include`。

---

### 3.3 Windows 同构 JSON `WM_COPYDATA` 传输层契约与模块化 C++20 桥接设计

#### 3.3.1 双通道 `WM_COPYDATA` JSON 帧契约（`windows/TrayProtocol.h` & `ui-gpui/windows/ipc_protocol.hpp`）

保留现有 `WM_APP` 轻量握手消息（`TrayProtocol::Ready = WM_APP + 110`、`TrayProtocol::Present = WM_APP + 112`、`Command::Exit`），**将状态与命令载荷彻底升级为与 macOS 100% 同构的 UTF-8 JSON**：

| 通道常量 | `dwData` 值 | 方向 | 载荷编码与大小上限 | 安全校验与防崩规则 |
| :--- | :--- | :--- | :--- | :--- |
| **`TrayProtocol::GpuiSnapshotJsonId`** | `0x47505501` | `MiDisplay.exe` (Tray) → `MiDisplayUI.exe` (GPUI) | UTF-8 JSON（无尾随 NUL 要求，按 `cbData` 字节切片），**传输层硬上限 `kMaxGpuiSnapshotJsonBytes = 131072`（128 KiB）** *(Rust `md_live_snapshot` 上限为 512 KiB，留 4× 安全裕度)* | 1. 接收方校验 `(HWND)wParam == trayHwnd` 且 `GetWindowThreadProcessId(sender, &pid) == trayPid`；<br>2. 校验 `cds->lpData != nullptr` 且 `0 < cds->cbData <= 131072`；<br>3. **发送端超限降级（绝不硬截断半截 JSON）**：正常完整快照实测约 `4–18 KiB`；若 `serialized.size() > 131072`，发送器按序裁剪非活跃已终结文件历史与剪贴板历史摘要并置 `"overflow": true` 重新序列化；若仍超限则拒绝发送并记日志；<br>4. 发送采用 `SendMessageTimeoutW(..., SMTO_ABORTIFHUNG, 150, &ok)`，超时走 500ms `PublishRetryTimer` 合并最新快照重推，绝不卡死托盘主线程。 |
| **`TrayProtocol::GpuiCommandJsonId`** | `0x47505502` | `MiDisplayUI.exe` (GPUI) → `MiDisplay.exe` (Tray) | UTF-8 JSON（`live::Request`：`{"version":1,"session":<u64>,"generation":<u32>,"key":<u32>,"request":<u64>,"op":"<str>","value":<u32>}`），**硬上限 `kMaxGpuiCommandJsonBytes = 4096`（4 KiB）** | 1. **禁止在 GPUI `MDProbeEvent(120)` 回调内同步调 `SendMessage`**：`host.cpp` 在 `event == 120` 回调内深拷贝 UTF-8 字节入有界队列（上限 64 条，满则丢弃最旧连续滑动或返回）并 `PostMessageW(endpoint, SubmitJson, 0, 0)` 异步发出；<br>2. `TrayHost` 校验 `(HWND)wParam == host.endpoint` 且 `senderPid == childPid`、`0 < cbData <= 4096`、`version == 1`、`session == GetCurrentProcessId()`；<br>3. 命令执行完毕后将 `ack = req.request` 与 `result = "<status>"` 写入下一帧 `Snapshot` 回推，闭环解除 GPUI 的 9s 命令超时计时器。 |

#### 3.3.2 `ui-gpui/src/` 解锁跨端同构的精确重构边界（M2 完成）

1. **`ui-gpui/src/live.rs:245-280`（移除 `WinRequest` 6-op 硬锁）**：
   - 删除 `#[cfg(target_os = "windows")]` 下的 `struct WinRequest` 与 `callback(121, ...)` 分支；**双端统一使用 JSON `live::Request` + `callback(120, data.as_ptr() as usize, data.len() as u32)`**。
2. **`ui-gpui/src/live.rs:358-362`（统一内置屏/外接屏选择）**：
   - 将 `#[cfg(target_os = "windows")] let send = !s.builtin;` 与 `#[cfg(not(target_os = "windows"))] let send = self.snapshot.preferences.is_some() && s.physical();` 合并为双端统一的 `let send = self.snapshot.preferences.is_some() && s.physical();`（在 G3 仅传 `displays` 无 `preferences` 的纯单测回放场景下仍兼容 `!s.builtin`）。
3. **`ui-gpui/src/live.rs:803-814`（统一原生实屏校准触发）**：
   - 移除 `#[cfg(windows)] let action = Action::Window(RULERS);` 分支；当 `live::has_layout()` 为真时，双端点击「校准屏幕」统一派发 `Device(Op::Setting(0, "layout.start", 0))` 拉起宿主原生实屏标尺浮层。
4. **`ui-gpui/src/live.rs:831, 901, 962, 1004, 1045` & `ui-gpui/src/lib.rs:55` & `ui-gpui/src/center.rs:1499`（解锁 Windows 显示管理交互）**：
   - 移除 `cfg!(target_os = "macos")` 对屏幕卡片右键菜单 `Op::Options(k, None)`、重命名铅笔按钮、端口主机归属映射区 `self.mapping(s)` 以及 `md_request` 命令 `21 | 22` 的限制；
   - 重命名交互：在 Windows 上点击重命名时通过 `callback(109, c_name_ptr, screen.key)` 直接由 `MiDisplayUI.exe` 弹出原生 Win32 `NativePrompt` 输入新名称并提交 `op = "profileName"` / 显示器别名（不在 D3D11 窗口上叠放透明 Win32 `EDIT` 子窗口，彻底避免 DirectComposition 合成闪烁！因此在 `lib.rs:414` 当 `cfg!(windows)` 时触发 `callback(109)` 后不挂 modal `30` 空壳）。
5. **跨平台文案与 Windows 专项槽位预留（`collaboration.rs` & `preferences.rs`）**：
   - `ui-gpui/src/center/collaboration.rs:73`：`"reveal"` 按钮文案改为 `if cfg!(windows) { "在资源管理器中显示" } else { "在访达中显示" }`；
   - `ui-gpui/src/center/preferences.rs:75-81`：`"在 Dock 中显示"` 行加 `#[cfg(target_os = "macos")]` 守卫（Windows 无 Dock）；
   - `ui-gpui/src/center/preferences.rs:84-116`：在 `#[cfg(windows)]` 下于「亮度与媒体键」分组增加两行快捷键录制项（`brightnessUpKey` → `op = "pref.recordBrightnessUp"` / `"pref.clearBrightnessUp"`，`brightnessDownKey` → `op = "pref.recordBrightnessDown"` / `"pref.clearBrightnessDown"`，字段带 `#[serde(default)]` 向后兼容 Mac）；
   - `ui-gpui/src/center/preferences.rs:119-144`：在 `#[cfg(windows)]` 下将系统权限三行标题映射为 `"系统输入服务 (UAC / 任务管理器)"`、`"蓝牙电台"`、`"Windows 防火墙协同端口"`；
   - `ui-gpui/src/center/preferences.rs:188`：关于页架构标签改为编译期精确匹配：`cfg!(target_os = "windows") => "Windows x64"`，`cfg!(all(target_os = "macos", target_arch = "aarch64")) => "Apple Silicon"`，`cfg!(all(target_os = "macos", target_arch = "x86_64")) => "Intel Mac"`。

#### 3.3.3 `ui-gpui/windows/` 模块化 C++20 桥接拆分（支撑 Mac `clang++` 单测与 M3-Win 并行 Wave）

将原 G3 单体 `g3.hpp` / `g3_ui.hpp` / `snapshot.hpp` 重构为 **「纯标准 C++20 协议与领域映射层（零 `<windows.h>` 依赖，Mac `clang++ -std=c++20 -Wall -Wextra -Werror` 直接编译单测）+ 薄 Win32 宿主层」**：

| 文件路径 | 平台依赖 | 职责边界（为 M3-Win Wave 1~4 提供严格互斥写集） |
| :--- | :--- | :--- |
| `ui-gpui/windows/ipc_protocol.hpp` | 纯 C++20（跨平台） | `GpuiSnapshotJsonId` / `GpuiCommandJsonId` 常量、128 KiB / 4 KiB 边界校验、RFC 8259 JSON 转义写入器 `JsonWriter`、零依赖轻量 `CommandJson` 解析器、稳定非零 `uint32_t` ID 分配表 `StableIdTable`（保证 `Screen.key`、`Track.id`、`Tile.id`、`Choice.id` 跨快照稳定且非零唯一）。 |
| `ui-gpui/windows/bridge_types.hpp` | 纯 C++20（跨平台） | 抽象宿主状态输入 DTO 与动作分派虚接口 `IHostBackend`，解耦序列化/命令校验逻辑与 `AppState` Win32 实例。 |
| `ui-gpui/windows/bridge_displays.hpp` | 纯 C++20（跨平台） | **M2 实现 G3 闭环，M3-Win Wave 1 填充 G4 全量**：`displays[]`、`detail`、`detail.tools` 序列化与 `select/light/input/power/refresh/all` + G4 `D04/D06/D08/D11–D27` 命令路由。 |
| `ui-gpui/windows/bridge_arrangement.hpp` | 纯 C++20（跨平台） | **M2 建骨架，M3-Win Wave 1 填充 G7 全量**：`layout` 毫米画布序列化、**12.0 mm 边缘/中线吸附 + 重叠拒绝（`"layoutDenied"`）+ 单步撤销栈**、`layout.*` 命令路由。 |
| `ui-gpui/windows/bridge_collaboration.hpp` | 纯 C++20（跨平台） | **M2 建骨架，M3-Win Wave 2 填充 G5 全量**：`collaboration` 10 组列表序列化（含 `N08` 防火墙、`K06` `InputService`、最近 10 条剪贴板元数据、8 并发 + 20 历史传输槽）与 `peer.*` 命令路由。 |
| `ui-gpui/windows/bridge_audio.hpp` | 纯 C++20（跨平台） | **M2 建骨架，M3-Win Wave 3 填充 G6 + `rust-core` 同步遥测**：`audio` 序列化（强制 **`hosts[0]` = Windows/bit0，`hosts[1]` = Mac/bit1**，保证每个 `Track.id` 全局唯一非零通过 `Mixer::valid()`）与 `audio.*` 命令路由。 |
| `ui-gpui/windows/bridge_preferences.hpp` | 纯 C++20（跨平台） | **M2 建骨架，M3-Win Wave 3 填充 G8 全量**：`preferences` + `EngineDiagnostics` 序列化（含 `S05` 亮度快捷键状态、更新进度、日志体积）与 `pref.*` 命令路由。 |
| `ui-gpui/windows/native_dialogs_win32.hpp` | 仅 `_WIN32` | Win32 原生模态 `NativePrompt`（输入/密文 Token/确认框）、`TransferCapsuleHud` 与精简 `VolumeHud` 宿主挂载。 |
| `ui-gpui/windows/host.cpp` | 仅 `_WIN32` | `MiDisplayUI.exe` 入口（`wWinMain`）、`WM_COPYDATA` JSON 收发、父进程存活 `CreateThreadpoolWait` 守望、GPUI 窗口圆角/无焦点点击穿透/工作区贴边布局。 |
| `ui-gpui/windows/tests/bridge_protocol_tests.cpp` | 纯 C++20（Mac + Win 双端必跑） | M2 即覆盖：4 KiB 命令解析与畸形 JSON 防御、128 KiB 快照超限 `"overflow": true` 优雅裁剪（永不输出半截 JSON）、PID/Session/Generation 单调防重放、G3 6-op 与 `ack`/`result` 状态机闭环；M3-Win 各 Wave 递增追加对应模块单测。 |

---

## 第 4 章：M3-Mac（`mac-gpui-core`）深度诊断与改造规格（`§M3-Mac`）

### 4.1 G9 暴露 3 大问题的源码级取证根因与精确修复规格

#### 4.1.1 问题 1：隐藏静置 10 分钟产生 `269,115` 次中断唤醒 / `1,610` 次包空闲唤醒 / `18.53s` CPU

- **取证结论（已排除 GPUI / Metal 隐藏重绘）**：
  - `docs/gpui/g9-profile.json:16` 记录 10 分钟静置期 `hidden_render_count: 0`（`HIDE_PANEL` 已销毁 GPUI 窗口句柄），且 G1 纯 GPUI 空载 10 分钟仅消耗 `0.15s` CPU。**`99.2%`（`18.38s / 18.53s`）的 CPU 与唤醒来自 `AppState` + `DisplaySession` 后台子系统**。
  - **头号元凶（占 `~99%` 中断唤醒 ≈ `457.5 Hz × 589s ≈ 269,460` 次）**：回查 G9 基准测试实时运行日志（`~/Library/Logs/MiDisplay/midisplay.log`）证实，即使 `AudioMixerCoordinator` 处于无对端连接的 `mode=bypass`（`port=0, sinks=0, aec=false`），仍持续采集并处理了 `59,965` 帧 10ms 麦克风音频！根因链路：
    1. `AudioMixerCoordinator.swift:1505-1506` 与 `AudioMixerModels.swift:450-455` 将缺失键的 `mixerState.micReceivers[localHostId]` 默认初始化为 **`true`**；
    2. `VirtualMicLoopbackBridge.detectVirtualMic`（`CoreAudioDirectedRenderer.swift:1879-1934`）检测到本机装有 `BlackHole 64ch`（`bridgeAvailable == true`）；
    3. `AudioMixerCoordinator.prepareMicPipelinePlan()`（`macos/Sources/App/AudioMixerCoordinator.swift:3116`）判定 `let needMicCapture = isLocalMic && !micMuted && (remoteWantsMic || (localReceivesMic && bridgeAvailable))` 为 **`true`**，无视了 `isDirectHardwareBypass == true` 且无远端订阅！
    4. 这在后台永久启动了 **3 条实时音频线程**：① `CoreAudioMicrophoneCaptureEngine` AUHAL 输入回调（`93.75 Hz` ≈ `55,200` 次唤醒，且导致系统菜单栏麦克风橙点常亮）；② `com.midisplay.mic-dsp-worker`（`CoreAudioDirectedRenderer.swift:1749`）在队列不足 480 采样时执行 **`usleep(2_000)` 500Hz 忙等轮询**（实测每秒产生 `~270` 次定时器中断唤醒 ≈ `159,000` 次）；③ `VirtualMicLoopbackBridge` 输出至 `BlackHole 64ch` 的 AUHAL 回调（`93.75 Hz` ≈ `55,200` 次）。三项合计 `457.5 Hz × 589s ≈ 269,460` 次，与实测 `269,115` 完全吻合！
    5. 同类忙等隐患还存在于非 bypass 态下的 `com.midisplay.audio-mixer-pump`（`AudioMixerCoordinator.swift:3352` 同样 `usleep(2_000)`）以及连接态下的 `AudioUdpMediaEngine.swift:1202`（`Darwin.poll(&pfd, 1, 15)` 每 15ms 空醒 `66.7 Hz`）。
  - **次要唤醒源（构成 `1,610` 次包空闲唤醒 ≈ `2.73 Hz` 及无效快照构建）**：
    1. `ClipboardSyncController.swift:679`：轮询条件写为 `isEnabled && (peerLink.pairedPeer != nil)`，导致对端离线时仍以 **`4.0 Hz`（`0.25s`, `tolerance = 0`）** 调 `NSPasteboard.general.changeCount` IPC；
    2. `PeerDiscovery.swift:723, 832`：每 **`2.0s`（`0.5 Hz`）** 执行两次 `getifaddrs` 并全网发 IPv4/IPv6 UDP 广播；
    3. `PeerLinkController.swift:2102`：每 **`2.5s`（`0.4 Hz`, `tolerance = 0`）** 触发自动重连探测；
    4. `SoftKvmController.swift:1525`：即使辅助功能已授权，仍永久每 **`3.0s`（`0.33 Hz`, `tolerance = 0`）** 轮询 `AXIsProcessTrusted()`；
    5. `ui-gpui/macos/Displays.swift:235-284`：后台每 10s BLE/ADB 续租触发 Combine `objectWillChange` → `DisplaySession.publish()`，在 **0 个可见 GPUI 窗口** 时仍全量执行 `CGDisplayCopyDisplayMode`、`Date.formatted` 时间格式化与各子模块快照构建；
    6. `ui-gpui/macos/main.swift:230-236`：快捷面板关闭期间仍常驻挂载 `NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseDown, .rightMouseDown])`，全局任意鼠标点击均唤醒本进程。

- **精确修复清单（7 条必做，写集均在 `macos/` 与 `ui-gpui/macos/`）**：
  1. **切断空闲麦克风与虚拟麦空转（消灭 99% 中断唤醒）**：
     - 在 `macos/Sources/Core/Audio/AudioMixerModels.swift:454` 与 `macos/Sources/App/AudioMixerCoordinator.swift:1506` 中，本机 `localHostId` 的 `micReceivers` 默认值改为 **`false`**（仅当用户在矩阵/转盘上显式勾选本机接收麦克风以桥接到虚拟声卡时才置 `true`）；
     - 在 `AudioMixerCoordinator.prepareMicPipelinePlan()`（`AudioMixerCoordinator.swift:3116`）增加旁路门控：当 `!peerLink.isConnected && !localReceivesMicExplicitlyEnabled` 时，`needMicCapture = false`，确保单机空闲时 **0 条 AUHAL / DSP 线程运行**（菜单栏麦克风指示器彻底熄灭）。
  2. **以事件信号量替代两处 `usleep(2_000)` 忙等 + 阻塞式 UDP `poll`**：
     - `CoreAudioDirectedRenderer.swift:1615-1756`（`mic-dsp-worker`）：由 AUHAL 输入回调写完环形缓冲后通过非阻塞信号量（`os_semaphore` / `DispatchSemaphore` 非重入计数或 `pthread_cond`）精确按 10ms 帧到达唤醒工作线程，彻底删除 `usleep(2_000)`；
     - `AudioMixerCoordinator.swift:3183-3355`（`audio-mixer-pump`）：改用 `mach_wait_until` 对齐 `5ms` 帧节拍（且当所有输入源持续静音且无活跃路由时挂起线程等待唤醒信号），删除 `usleep(2_000)`；
     - `AudioUdpMediaEngine.swift:1191-1208`：配一对本地唤醒管道 `wakePipeFds`，将 `Darwin.poll(&pfds, 2, -1)` 设为无限阻塞直到数据包到达或 `stop()` 写唤醒管道退出，消灭 15ms 空转唤醒。
  3. **隐藏态短路 `DisplaySession.publish()`（`ui-gpui/macos/Displays.swift` & `main.swift`）**：
     - 在 `GPUIHost` / `DisplaySession` 维护当前打开的 GPUI 窗口集合掩码 `openWindowRoles: UInt32`；
     - 当 `openWindowRoles == 0 && level == nil && banner == nil && !force` 时，`schedule()` / `publish()` **立即置 `needsPublishOnPresent = true` 并直接返回**（零 `CGDisplayCopyDisplayMode`、零 JSON 序列化）；在打开任何窗口（`send(1)` / `send(2)` / `presentLevel` / `notify`）前，若 `needsPublishOnPresent` 为真则先同步执行一次 `publish(force: true)`，保证首帧数据 100% 最新。
  4. **收紧剪贴板轮询（`ClipboardSyncController.swift:679`）**：将 `shouldPoll` 改为 `isEnabled && peerLink.isConnected`，并设置 `timer.tolerance = 0.1`（离线时 0 Hz）。
  5. **停掉已授权后的辅助功能 3s 轮询（`SoftKvmController.swift:1525`）**：当 `isAccessibilityTrusted == true` 时停掉 3s 定时器，改为监听 `NSApplication.didBecomeActiveNotification` 及 `CGEvent.tapCreate` 失败事件按需复核。
  6. **网络发现与重连退避节流（`PeerDiscovery.swift` & `PeerLinkController.swift`）**：未配对（`pairedPeer == nil`）且 GPUI 控制中心未打开时停发 2s 周期性全网广播（打开控制中心或点「扫描」立即恢复）；已配对但对端离线时，`autoReconnectTimer` 采用退避周期 `2.5s → 5s → 10s → 15s` 并设 `tolerance = 1.0`。
  7. **按需挂载面板外点鼠标监听器（`ui-gpui/macos/main.swift:230`）**：仅在 `panel` 打开（`event == 1`）时安装 `NSEvent.addGlobalMonitorForEvents`，在 `panel` 收起（`event == 102` / `send(7)` / `send(5)`）时立即 `NSEvent.removeMonitor`，隐藏态零鼠标事件唤醒。
  - **修复后量化验收红线**：10 分钟隐藏静置（无活跃音频播放与跨屏操作）下，`hidden_render_count == 0`，累计 CPU **`< 1.5s`**（较 `18.53s` 下降 > 90%），中断唤醒 **`< 1,500` 次**（较 `269,115` 下降 > 99%）。

#### 4.1.2 问题 2：冷启从 `178 ms` 涨到 `451 ms`（首启 `2.1–3.5s`）与 RSS `~146 MiB`

- **取证成因拆解**：
  1. **`AudioMixerCoordinator.init()` 启动期误创建再销毁 CoreAudio `CATap` 聚合设备（白白阻塞主线程/音频服务 `~110 ms` + 随后拉起麦克风/BlackHole `~109 ms`）**：`midisplay.log` 显示每次冷启在 `AudioMixerCoordinator.init()`（L404）时 `audioOutputMonitor.cachedAllEndpoints` 尚为空，导致 `AudioBypassPolicy` 误判 `bypass = false`，立即向 `coreaudiod` 申请创建 `CoreAudioProcessTapCapture` 聚合设备（耗时 `98–113 ms`），`120 ms` 后端点目录加载完毕又立刻将其销毁切回 `DirectHardwareBypass`！
  2. **嵌入并重复注册 `40.4 MiB` CJK 字体 + 全量拷贝 11 张 PNG 贴图**：`ui-gpui/src/lib.rs:226-231` 通过 `include_bytes!` 嵌入了 3 套完整 `NotoSansSC-{400,500,600}.ttf`（**`30.3 MiB`**），而 `g4.sh:34` + `main.swift:221` 又在 `Contents/Resources/` 额外打入并二次注册了 `10.1 MiB` `NotoSansSC-400.ttf`；同时 `ui-gpui/src/kit.rs:53-71` 首次访问任意图标即一次性 `to_vec()` 解码全部 11 张 PNG（其中仅以 29–43pt 渲染的 `AppLogo-Mac.png` 原图高达 `772 KiB`）。
  3. **首启 `2.1–3.5s` 来自 `runtime_shaders` 首次 `MTLCompilerService` 编译**：如 §1.4 实测，本机未装 `MetalToolchain` 时关闭 `runtime_shaders` 会导致编译报错；首启编译一次后 macOS Metal 磁盘缓存自动将后续冷启压至毫秒级。
  4. **启动阶段同步串行阻塞 I/O**：`AppState.init()` 在首窗呈现前同步执行了 `LaunchAtLogin.currentStatus()`（`SMAppService` XPC）、`AppLogger.shared.totalLogSizeBytes()`（日志目录 `stat`）、`PeerLinkController.start()`（立即发起 32 并发 `/24` LAN 扫描）以及无条件强弹 `1110×776` 控制中心大窗。

- **精确优化规格（5 条必做）**：
  1. **根除启动期 `CATap` 假阳性抖动（立省 `~220 ms`）**：在 `AudioMixerCoordinator.init()` 中禁止在 `audioOutputMonitor` 完成首次同步默认输出探测前调用 `reconcileAudioPipeline()`；配合 §4.1.1 默认不拉起空闲麦克风，启动阶段 CoreAudio 聚合设备/AUHAL 创建开销降至 **0 ms**。
  2. **macOS 生产构建切换原生系统字体 `".AppleSystemUIFont"`（立省 `40.4 MiB` 体积与 `~30 MiB` RSS，完全契合 `DESIGN.md` §3 SF Pro + PingFang SC 规范）**：
     - 在 `ui-gpui/src/scene.rs` 定义常量 `pub const UI_FONT: &str`：当 `#[cfg(all(target_os = "macos", not(feature = "snapshots")))]` 时取 `".AppleSystemUIFont"`，当 Windows 或启用 `--features snapshots`（G2 跨端像素级基准截图测试）时保持 `"Noto Sans SC"`；
     - 在 `ui-gpui/src/lib.rs:225-231` 用相同的 `#[cfg(any(not(target_os = "macos"), feature = "snapshots"))]` 包裹 `add_fonts(NotoSansSC-400/500/600.ttf)`；
     - macOS `build.sh` 不再向 `Contents/Resources/` 拷贝 `NotoSansSC-400.ttf` 与 `NotoSansSC-OFL.txt`，删除 `ui-gpui/macos/main.swift:221-223` 的 `CTFontManagerRegisterFontsForURL` 重复注册与冗余 `AppLogo-Mac.png` Dock 图标覆盖（保留 `AppIcon.icns`）。
  3. **贴图按槽位 `OnceLock` 懒加载与 `AppLogo` 尺寸瘦身（`ui-gpui/src/kit.rs:53-71`）**：
     - 将 `static IMAGES: LazyLock<Vec<Arc<Image>>>` 改为 `static IMAGES: [OnceLock<Arc<Image>>; 11]`，调 `art(i)` 时仅解码第 `i` 张资源（打开快捷面板不再解码控制中心壁纸，反之亦然）；
     - 将 `ui-gpui/assets/AppLogo-Mac.png` 与 `AppLogo-Windows.png` 无损等比缩放到 `256×256`（足够 3× Retina 渲染 43pt 徽标，单图 `< 35 KiB`）。
  4. **生产启动默认静默驻留菜单栏 + 非关键服务延后异步初始化**：
     - 正常无参启动（如开机自启、覆盖安装重启）仅挂载 `NSStatusItem` 菜单栏图标进入就绪态，**不主动强弹 `CENTER` 大窗**（仅当首次安装无任何已存配置、用户双击 Dock/Finder 触发 `on_reopen`、或显式传 `--center` / `--panel` 参数时才开窗）；
     - 将 `PeerLinkController.start()`、`ExternalDisplayController.startProbe()`、`LaunchAtLogin.currentStatus()` 与 `totalLogSizeBytes()` 延后到 `event == 100` 菜单栏图标显示后的异步 `Task` 执行。
  5. **可选离线着色器探测（零风险加成）**：在 `Cargo.toml` 保持默认启用 `runtime_shaders` 确保任何无 `MetalToolchain` 的 Mac 100% 可编；无需强制下载 `MetalToolchain`。

#### 4.1.3 问题 3：退出后立即重开偶发无日志空退

- **取证源码根因**：
  1. 旧进程收到退出指令（`send(6)`）后，`DisplaySession.stop()` 同步执行 `restoreSystemDisplaysBeforeExit()` + `releasePortHostLeaseBeforeExit()`（最多 `160ms` RunLoop 冲刷）+ CoreAudio 释放，实测耗时 **`191–386 ms`** 进程才彻底退出。
  2. 新进程启动时，**`ui-gpui/macos/main.swift:781-787`** 在尚未初始化任何日志（`log(...)` 在第 804 行）之前执行：
     ```swift
     if let identifier = Bundle.main.bundleIdentifier,
        let existing = NSRunningApplication.runningApplications(withBundleIdentifier: identifier)
         .first(where: { $0.processIdentifier != getpid() && !$0.isTerminated }) {
         existing.activate(options: [.activateIgnoringOtherApps])
         exit(0)
     }
     ```
     此时垂死的旧进程 `!existing.isTerminated` 仍为 `true`！新进程向即将死亡的旧进程发 `activate` 后直接 **`exit(0)`**，几毫秒后旧进程完成死亡，最终系统里 **0 个存活实例、0 行日志输出**！
  3. 同时 `main.swift:788-802` 的崩溃计数键 `bootKey`（`"gpui.arm64.unfinishedLaunch"`）仅在 `CENTER` 窗口完成 `groupReady(2)` 时清零，若改为菜单栏静默启动会误累加触发安全模式误判。

- **精确修复规格（`macos/Sources/GPUI/main.swift`）**：
  1. **用显式生命周期可控的 POSIX `flock` 文件锁替代裸 `NSRunningApplication` 早退**：
     - 锁文件路径：`~/Library/Application Support/MiDisplay/instance.lock`（打开 `O_CREAT | O_RDWR`，设置 `FD_CLOEXEC` 以防子进程 `adb` 继承锁句柄！）。
     - **旧实例退出第一步先放锁**：在 `event == 101`（`on_app_quit`）入口的**第一行**（早于 `hardware?.stop()` 耗时清理！）立即设置 `isShuttingDown = true` 并调用 `flock(instanceLockFd, LOCK_UN); close(instanceLockFd)` 释放单实例锁。
     - **新实例抢锁与退避重试**：新进程启动时先初始化 `AppLogger`，随后尝试 `flock(fd, LOCK_EX | LOCK_NB)`：
       - 若立即获锁 → 写入当前 PID，正常启动；
       - 若获锁失败（`EWOULDBLOCK`） → 循环最多 **15 次 × `100 ms`（共 `1.5s`）** 重试 `flock(fd, LOCK_EX | LOCK_NB)`（完美跨过旧实例任何尾声清理期）；
       - 若 `1.5s` 后锁仍被持有 → 说明确有真实活跃实例在运行，此时才调用 `NSRunningApplication...activate`（唤醒活跃实例打开控制中心）并记录一条 `AppLogger.shared.info("检测到已有运行中实例 (pid=...)，已激活既有实例并退出")` 后 `exit(0)`。
  2. **`bootKey` 清零时机修正**：在 `event == 100`（`startHost` 完成菜单栏挂载后）立即清零 `UserDefaults` 的 unfinished-launch 计数，不再绑定 `groupReady(2)`。
  - **验收标准**：编写自动化循环压测脚本连续 **10 次**「优雅退出 → 0ms 立即重开」（含开启软关闭副屏状态下的退出重开），**10/10 成功率，0 空退，日志记录完整**。

---

### 4.2 `rust-core` 状态透出最小同构 JSON 契约（Mac & Windows 100% 同构）

为保证双端 Rust 视图层零分叉且完全向后兼容既有快照单测，采用 `#[serde(default)]` 可选扩展字段在控制中心「音频路由」与「通用设置 / 诊断」透出 `core-rs` 真实运行态：

1. **扩展 `ui-gpui/src/live/audio.rs` 的 `Mixer` 结构体**：
   ```rust
   #[derive(Debug, Clone, Default, Deserialize, PartialEq, Eq)]
   #[serde(rename_all = "camelCase", default)]
   pub(crate) struct AudioSyncTelemetry {
       pub backend: String,        // "rustSyncV3" | "legacy"
       pub mode: String,           // "bypass" | "solo" | "sync"
       pub codec: String,          // "pcm16" | "opus" | "idle"
       pub secure: bool,           // Phase 3.5 mda2-aead-v1 AEAD 激活态
       pub clock_synced: bool,     // M2 凸包媒体时钟锁定态
       pub clock_offset_us: i64,   // 对端 - 本机时钟偏移 (us)
       pub sync_error_us: i32,     // worst_audio_sync_err_us / RenderResult.sync_error_us
       pub calibration: String,    // "idle" | "running" | "ok:+12.4ms" | "failed"
   }
   // Mixer 新增字段：
   #[serde(default)]
   pub sync: Option<AudioSyncTelemetry>,
   ```
   - **新增音频命令 `op`**：`"audio.calibrate"`（`key = <output.id | 0>`, `value = 0`）→ 调用 `RustAudioSyncBridge` 的 `md_audio_start_chirp_calibration` 触发 20ms Log-Chirp 声学延迟校准，并在轮询到 `md_audio_poll_calibration_result` 完成时更新 `calibration` 字符串；
   - **UI 呈现（`ui-gpui/src/center.rs` 音频页）**：当 `mixer.sync` 存在时，在控制中心音频页高级状态卡片单色克制展示：`模式（直通 / Solo 零延迟 / Sync 跨端同步）`、`编码（PCM16 无损 / Opus 5ms CELT + AEAD 加密徽标）`、`时钟偏移与同步误差（±X.X ms）` 以及 `「声学延迟校准」` 按钮（遵循 `DESIGN.md` 单色胶囊规范，不用蓝/花哨色块）。

2. **扩展 `ui-gpui/src/center/preferences.rs` 的 `Preferences` 结构体**：
   ```rust
   #[derive(Debug, Clone, Default, Deserialize, PartialEq, Eq)]
   #[serde(rename_all = "camelCase", default)]
   pub(crate) struct EngineDiagnostics {
       pub abi_version: String,        // "1.0 (0x00010000)"
       pub audio_backend: String,      // "rustSyncV3" | "legacy"
       pub kvm_backend: String,        // "rustCoreV3" | "legacy"
       pub transfer_backend: String,   // "rustCoreV3" | "legacy"
       pub transfer_protocol: String,  // "v3-blake3-lz4" | "v2-legacy"
       pub kvm_polling_hz: u32,        // 0 | 250 | 500 | 1000
       pub peer_rtt_us: i32,           // min_peer_rtt_us (-1 为未连接)
   }
   // Preferences 新增字段：
   #[serde(default)]
   pub engine: Option<EngineDiagnostics>,
   ```
   - **数据源映射（Mac & Win 完全一致）**：直接从 `MdCoreSnapshotPod`（`md_core_read_snapshot_pod` 240B 零分配读取）+ `AudioMixer` / `SoftKvm` / `ClipboardSync` 当前活跃后端枚举填充，展示在控制中心「通用设置 → 诊断与日志」分组顶部只读摘要行。

---

### 4.3 退役旧 SwiftUI 主界面与正式构建/升级全链路接入

#### 4.3.1 `macos/Sources/` 全量文件去留裁决表（共 92 个既有 `.swift` + 8 个 GPUI 宿主 `.swift`）

1. **从 `build.sh` 编译列表移除并退役删除的 13 个纯旧版 SwiftUI 主界面文件（均位于 `macos/Sources/App/`）**：
   - `MonitorSwitchApp.swift`（由 GPUI `main.swift` 接管入口与菜单/信号/URL/Reopen）
   - `MenuBarController.swift`
   - `PanelContent.swift`
   - `OnboardingView.swift`
   - `SettingsView.swift`
   - `PeerSettingsView.swift` *(⚠️ 移除前必做：将其第 1433–1473 行的纯规则枚举 **`enum KvmShortcutRules`** 迁入 `macos/Sources/App/SoftKvmController.swift`，因为 `Collaboration.swift:189,194` 直接调用了它！)*
   - `ExternalDisplaySettingsDetailView.swift`
   - `AudioMixerDeckView.swift`
   - `AudioRouterDialView.swift`
   - `AudioRouterMatrixView.swift`
   - `AudioRouterTapeView.swift`
   - `AudioSettingsPaneView.swift`
   - `HostOSLogo.swift`

2. **移除上述 13 个文件前必须同步完成的 4 处内部解耦编辑**：
   - **`macos/Sources/App/AppState.swift`**：
     - 注入轻量回调闭包：`var onOpenControlCenterPage: ((Int) -> Void)?`、`var onDismissQuickPanel: (() -> Void)?`、`var onRequestGracefulQuit: (() -> Void)?`（由 `DisplaySession.init` 绑定到 `send(12, page); send(2)`、`send(7)`、`send(6)`）；
     - 将 L2822–2869 中对 `MenuBarController.shared`、`MainWindowController.shared`、`OnboardingPanelController.shared`、`SettingsPanelController.shared` 的调用全部替换为上述闭包；
     - **关键升级安全点（L3034 `installAvailableUpdate()`）**：脱离启动自动更新脚本后，将裸 `NSApp.terminate(nil)` 改为 `if let quit = self.onRequestGracefulQuit { quit() } else { NSApp.terminate(nil) }`，确保在 GPUI `QuitMode::Explicit` 下 100% 走 `send(6)` → `event 101` → `restoreSystemDisplaysBeforeExit()` 恢复软关闭屏幕后再退出供更新脚本原子替换！
   - **`macos/Sources/App/PeerLinkController.swift:1120`**：将判断协同设置窗是否在前台的 `win.title == SettingsPane.synergy.windowTitle` 替换为 `AppState` 注入的 `isSynergyPageVisibleProvider?() ?? false`。
   - **`macos/Sources/App/ClipboardSyncController.swift`、`ExternalDisplayController.swift`、`GlobalHotkeyManager.swift`、`MonitorController.swift`、`ScreenCalibrationController.swift`、`ScreenCalibrationOverlay.swift`、`VolumeHUD.swift`**：去掉 `#if GPUI_G3` 条件编译宏，使 GPUI 联动与校准 `Esc` 整轮回滚成为唯一正式路径。
   - **将 `ui-gpui/macos/{main,Displays,Management,Tools,Collaboration,Audio,Arrangement,Preferences}.swift` 迁入 `macos/Sources/GPUI/`**（或保持固定目录并由 `build.sh` 统一收集），清理开发期 `"MiDisplay · GPUI G9"` 标题后缀为正式品牌名 `"MiDisplay"`，菜单栏图标使用正式版 `MenuBarIcon.image(...)`（去掉 `" G9"` 文本尾巴）。

3. **必须完整保留的文件清单（87 个 `.swift` 文件）**：
   - `macos/Sources/Core/**/*.swift`：**全部 58 个文件保留**（含 `AppUpdater.swift`、`UpdateChecker.swift`、`MenuBarPanelPlacement.swift`［被 `MenuBarPanelTests.swift` 单测覆盖］、`AlphaDimmingOverlay.swift` 及全部 `Audio/`、`Ddc/`、`Peer/`、`Synergy/` 核心引擎）；
   - `macos/Sources/App/*.swift`：**保留 21 个文件**：`AppState.swift`、`AudioMixerCoordinator.swift`、`ClipboardSyncController.swift`、`CursorPortalOverlay.swift`、`DesignSystem.swift`、`DisplayIdentifierOverlay.swift`、`ExternalDisplayController.swift`、`GlobalHotkeyManager.swift`、`MacDragSessionMonitor.swift`、`MenuBarIcon.swift`、`MonitorController.swift`、`MonitorController+PortHost.swift`、`MonitorOrientationIcon.swift`、`PasteTargetResolver.swift`、`PeerLinkController.swift`、`ScreenCalibrationController.swift`、`ScreenCalibrationOverlay.swift`、`SoftKvmController.swift`、`TransferCapsuleView.swift`、`VolumeHUD.swift`、`VolumeKeyInterceptor.swift`；
   - `macos/Sources/GPUI/*.swift`：**8 个 GPUI 宿主桥接文件**（含 `Tools.swift` 内的 `NativePrompt`）。

#### 4.3.2 正式构建、签名与覆盖升级脚本改造清单

| 脚本路径 | 精确改动要求与不变红线 |
| :--- | :--- |
| **`./build.sh`** | 1. 调用 `"${ROOT_DIR}/scripts/build-rust-mac-bundle.sh"`（默认 `ARCHS="arm64 x86_64"`）产出通用静态库 `build/rust-mac/libmidisplay_mac.a`；<br>2. 收集 `macos/Sources/Core` (58) + `macos/Sources/App` (21) + `macos/Sources/GPUI` (8)，移除 `-parse-as-library`（以 `GPUI/main.swift` 为唯一顶层入口，或将其封入 `@main enum MiDisplayMain` 保留 `-parse-as-library`），传入 `-import-objc-header macos/Sources/GPUI/midisplay_mac_bridge.h`；<br>3. 链接参数：`-target "${arch}-apple-macos13.0" -I third_party/webrtc_aec3/include -I core-rs/include -L build/rust-mac -lmidisplay_mac -lc++ -liconv` 及 GPUI 所需的 11 个系统 Framework（`ApplicationServices`, `CoreVideo`, `Carbon`, `AppKit`, `CoreText`, `Security`, `UserNotifications`, `QuartzCore`, `CoreGraphics`, `UniformTypeIdentifiers`, `Metal`）；<br>4. `lipo -create` 合成通用二进制 `$APP/Contents/MacOS/MiDisplay`，拷入 `AppIcon.icns`、3 个设备端 `.jar`、`MiDisplayBLE.apk`、通用 `adb`、`LICENSE`、`THIRD_PARTY_LICENSES.md`；<br>5. **分层稳定签名保持 100% 原样**：先独立签 `Contents/Resources/adb`，再以锚定 `subject.OU` 的 DR 签主包，强校验 `codesign --verify --deep --strict` 通过且无 `cdhash`。 |
| **`./test.sh`** | **保持极速只编 `macos/Sources/Core` + `macos/Tests` + `scripts/build-rust-core-macos.sh`（`MIDISPLAY_RUST_HOST_ONLY=1`）**，不耦合 GPUI 窗口层；顺手在末尾串联 `./scripts/test-windows-portable-macos.sh` 或在门禁中并列必跑。 |
| **`./install.sh`** & **`./scripts/package-pkg.sh`** | `pkill -TERM -x MiDisplay` 发送 `SIGTERM` → 已核实 `Displays.swift:125-131` 通过 `DispatchSource.makeSignalSource(signal: SIGTERM)` 调用 `send(6)` 走优雅退出并恢复软关闭屏幕，随后同卷原子替换 `/Applications/MiDisplay.app`（`BundleIsRelocatable=false`），无需更改协议，仅须实测覆盖升级与回滚全绿。 |
| **`./scripts/release-macos-local.sh`** | 保持「云端 `ubuntu-latest` 拉固定签名 APK + `windows-2022` 构建 Windows 产物 + 本机 Mac Universal 构建验签上传 + 8 项资产齐备后 `prune-old-releases.sh`」主流程不变；在本地预检段补充 `(cd ui-gpui && cargo test --locked)` 与组合静态库 `nm` 校验。 |

---

## 第 5 章：M3-Win（`win-gpui-parity`）全量功能对齐、旧 WinUI 退役与打包规格（`§M3-Win`）

### 5.1 G4–G8 + Windows 专项逐字段、逐命令全量后端映射表

#### 5.1.1 数据流与内存预算总原则
- **`MiDisplay.exe`（托盘宿主，单状态所有者）** 持有 `AppState` 全部硬件与协同引擎，按 §3.3 模块化 C++20 桥接器（`bridge_displays.hpp` / `bridge_arrangement.hpp` / `bridge_collaboration.hpp` / `bridge_audio.hpp` / `bridge_preferences.hpp`）直接从 `AppState` + `Config` 生成同构 UTF-8 JSON `Snapshot`（≤ 128 KiB），通过 `WM_COPYDATA`（`GpuiSnapshotJsonId = 0x47505501`）推送给 **`MiDisplayUI.exe`**，并接收 `GpuiCommandJsonId = 0x47505502` 执行命令与回写 `ack`/`result`。
- 纯 `std::string` JSON 组装在 `MiDisplay.exe` 中仅增加 `< 200 KiB` 瞬时堆缓冲（托盘常驻私有工作集维持 `~6–9 MiB`，远低于 `15 MiB` 硬门禁）；**严禁在 `MiDisplay.exe` 空闲态新增常驻轮询线程或提前加载 `d2d1.dll`/`dwrite.dll`/`d3d11.dll`**。
- 原生模态输入框（`NativePrompt`：IP、蓝牙配对 Token、自定义 DDC 端口、显示器尺寸、改名、确认弹窗）、`IFileOpenDialog` 目录选择、`GetSaveFileNameW` 日志导出、`TransferCapsuleHud` 与精简 `VolumeHud` 均运行在 **`MiDisplayUI.exe`** 侧（蓝牙 Token 等敏感输入经本地模态框校验后直接写入同用户 `HKCU\Software\Wuhan\MiDisplay` 并通知 `TrayHost` `DeviceChanged`，绝不写入 GPUI JSON 快照或日志）。

#### 5.1.2 G4 — 高级显示管理、智能连接与 DDC 工具映射（`D04`, `D06`, `D08`, `D11`–`D27`）

| 编号 | 功能项 | GPUI JSON 字段路径 & 命令 `op` | `windows/` 精确 C++ 类 / 成员 / 方法映射 |
| :--- | :--- | :--- | :--- |
| **D04** | 硬件对比度（VCP `0x12`） | `displays[i].detail.{ddc, contrast}`（不支持传 `-1`）<br>`op="contrast"`, `key=<screen>`, `value=0..100` | 读：`MonitorEntry::ddcContrast.{supported, current, maximum}`<br>写：`AppState::BeginContrastDrag()` + `AppState::SetContrast(int)` → `DdcMonitor::Manager::SetContrastAsync(...)` |
| **D06** | 画面模式、HDR 徽标与精密控光 | `detail.{smart, connected, picture(-1\|0..2), hdr, dimming(-1\|0..3)}`<br>`op="picture"` (`0..2`), `op="dimming"` (`0..3`) | 读：`MonitorEntry::{pictureMode, isHdr, hdrActive, localDimming}`（含 `AlphaDimmingOverlay::QueryDisplayAdvancedColorEnabled`）<br>写：`AppState::SetPictureMode(int)`、`AppState::SetLocalDimming(int)` |
| **D08** | 多屏同步切换输入源 | `detail.{multi, sync}`<br>`op="sync"`, `value=0\|1` | 读：`AppState::SyncInputSwitch()`（`Config::SyncInputSwitch()`）<br>写：`AppState::SetSyncInputSwitch(bool)`；启用时切源联动 `AppState::SwitchAllDisplaysInput(...)` |
| **D11** | 显示拓扑恢复/重建 | `detail.{rebuild, phase}`<br>`op="rebuild"`, `value=0`（两步确认） | 读：`detail.rebuild = (SystemDisplay::CcdSoftDisconnectManager::Instance().TrackedCount() > 0 \|\| !m_inactiveAvailableDisplays.empty())`<br>写：调用 `CcdSoftDisconnectManager::Instance().RestoreAll()` + `::SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY \| SDC_USE_DATABASE_CURRENT)` + `AppState::RefreshPhysicalDisplays()` |
| **D12** | 最后一块屏保护与崩溃恢复 | `displays[i].canOff`（活跃屏 `< 2` 时强制 `false`，拒绝对单屏软关闭返回 `"protected"`）；`op="all"` 唤醒全部 | `AppState::ToggleDisplaySoftDisconnect`（`< 2` 屏拦截）+ `AppState::PrepareForShutdown()` & `TrayHost.cpp` `EmergencyRestoreDisplaysOnCrash()`（原子解锁光标、恢复 Gamma、关闭遮罩、恢复 CCD） |
| **D13** | 互换两台同型号显示器对应关系 | `detail.swap`<br>`op="swap"`, `value=0`（两步确认） | 读：`AppState::CanSwapDisplayBindings()`<br>写：`AppState::SwapDisplayBindings()`（置 `manualDisplayOverride = true` 并交换 `linkedDisplayKey`） |
| **D14** | 全量屏幕目录（内置/智能/DDC/虚拟/离线历史）与接口归属 | `displays[]`（`detail.kind`: `"display"\|"virtual"\|"offline"`, `detail.main`, `ports[{code, label, host}]`）<br>`op="win"` (`host=0`), `op="mac"` (`host=1`), `op="auto"` (`host=-1`), `value=port.code` | 在线物理屏：`AppState::m_displays`（虚拟屏识别 `MonitorEntry::isDisplayLinkOrVirtual`）；离线配置：`m_monitors` 中 `!hasPhysicalDisplay && !isSyntheticExternal` 项；接口归属：融合 `PortHostSync` 硬件/协同租约与 `HKCU\Software\Wuhan\MiDisplay\PortHostOverridesJson` 本地标记 |
| **D15** | 显示器改名与离线配置遗忘删除 | GPUI `event=109` 弹 `NativePrompt` → `op="profileName"`；离线项 `op="forget"` | 智能屏写 `Config::MonitorProfile::name` → `Config::SaveMonitors` → `AppState::DeviceChanged()`；纯 DDC/内置屏持久化至 `HKCU\...\DisplayAliasesJson`；`forget` 从 `Config::LoadMonitors()` 移除对应 `id` 后保存并调 `DeviceChanged()` |
| **D16** | 局域网扫描智能显示器与游离 IP 池 | `detail.tools.{scanning, addresses: Vec<Choice>}`<br>`op="scan"` | 后台线程运行 `LanScanner::ScanAdbMonitors()`（31B `CNXN` 真实 `adbd` 校验，过滤 TUN/VPN/WSL 虚拟网卡）+ `Adb::ConnectedDevices()`，经 `ScreenIpBinding::ReconcileDiscoveredIps(...)` 生成未绑定 `addresses` |
| **D17** | 绑定 / 拖拽迁移互换 / 解绑 IP ↔ 屏幕 | `op="bind"`, `op="move"`, `op="unbind"` | 直接复用 `windows/ScreenIpBinding.h` 纯函数引擎：`BindIpToScreen`（先 `Adb::Probe`）、`MoveOrSwapScreenBinding`（原子迁移/互换 ADB+BLE 凭据）、`UnbindScreenIp`（保留已配对 BLE 凭据）→ `Config::SaveMonitors` → `AppState::DeviceChanged()` |
| **D18** | 无线 ADB 开关、地址编辑、连通测试与服务重启 | `tools.{address, adb, feedback}`<br>`op="adb"`, `"address"`, `"test"`, `"restart"`, `"permissions"` | `Config::Normalize(raw)` 规范化 `:5555`；`Adb::Probe(addr)` 返回耗时/错误；`Adb::RestartServer()` 重启内置 `adb.exe`；`"permissions"` 触发 `AppState::AllowFirewallRules()` |
| **D19** | 通过 ADB 一键自动部署并配对蓝牙 | `tools.{available, busy, feedback}`<br>`op="deploy"` | `available = BleProvisioner::BundledApkPath().has_value()`；后台调用 `BleProvisioner::ProvisionViaAdb(adbAddr, existingToken, onProgress)`（免踢既有主机写 Token 并读 8-hex `deviceId`）→ 写回 `MonitorProfile` → `AppState::DeviceChanged()` |
| **D20** | 蓝牙扫描发现与手动配对 | `tools.{paired, ble, searching, devices}`<br>`op="ble"`, `"discover"`, `"endDiscovery"`, `"pair"` | `BleManager::StartDiscovery()` / `StopDiscovery()`（WinRT BLE 广播回调填充 `devices`）；`op="pair"` 在 `MiDisplayUI.exe` 弹原生双字段模态框（Device ID + 密文 Token），经 `BleProtocol::NormalizeDeviceId` 与 `BleProtocol::IsValidToken` 校验后落盘 `Config::SaveMonitors` |
| **D21** | 连接状态汇总与经 ADB 修复蓝牙鉴权 | `detail.status`, `tools.repair`<br>`op="repair"` | 读：`AppState::CanRepairBleViaAdb()`（`bleAuthFailed && adbOnline`）<br>写：`AppState::RepairBleAuthViaAdb()` |
| **D22** | 外部 URL Scheme | Mac `event=122`（Windows 无历史注册表协议，标 `N/A` 不强加注册表污染） | 保持 Windows 单实例命令行唤醒托盘面板语义不变 |
| **D23** | DDC/CI 硬件能力重探测 | `detail.{ddc, probing}`, `tools.{backend, capabilities}`<br>`op="probe"` | 读：`MonitorEntry::{ddcProbed, ddcProbing, ddcHardwareSupported, ddcBrightness, ddcContrast, ddcVolume, ddcInputSupported}`<br>写：`AppState::ReprobeDdc(int slot)` |
| **D24** | 软件亮度降级（Tier 3 Gamma / Tier 4 遮罩） | `tools.{gamma, alpha}`, `channel`<br>`op="backend"`, `value=0(自动)\|1(Gamma)\|2(遮罩)` | 更新 `ExternalDisplayPref::forceSoftwareGamma`（`Config::UpsertExternalDisplayPref`）与 `Config::SetForceAlphaOverlay(displayKey, bool)` → `AppState::ReloadExternalDisplayPrefs()` + `SystemDisplay::GammaBlanker` / `AlphaDimmingOverlay::OverlayManager` |
| **D25** | 自定义 DDC 输入端口（含 16-bit 与 `0xF4`） | `tools.ports`（`id = (opcode << 16) \| code`）<br>`op="portAdd"`, `"portEdit"`, `"portRemove"`, `"portReset"` | `DdcProtocol::ParseInputPortSpecString` 解析 `"0x1B"` / `"0x0F01"` / `"0xF4:0x0090"`，读写 `ExternalDisplayPref::customInputPorts` 并调用 `AppState::ReloadExternalDisplayPrefs()` |
| **D26** | 安全 DDC 端口学习向导 | `tools.candidates`（排除当前锚定本机口）<br>`op="learn"`, `"savePort"` | `DdcProtocol::BuildInputLearningCandidates(..., /*excludeAnchoredLocal=*/true)`；`learn` 经原生确认框后调 `AppState::SwitchDdcInput(spec)`；`savePort` 追加至 `customInputPorts` 并刷新 |
| **D27** | 脱敏硬件兼容性报告 | `op="report"` → 回执 `result="copied"` | 调用 `AppState::CopyDiagnosticReportToClipboard()`（内部基于 `DiagnosticReportBuilder.h` 自动脱敏 IP/主机名/用户名/序列号/路径/设备 ID） |

#### 5.1.3 G5 — 跨机协同、Windows 防火墙、软 KVM、`MiDisplayInputService`、剪贴板与并行文件传输映射（`N01`–`N08`, `K01`–`K08`, `C01`–`C04`, `F01`–`F08`）

| 编号 | 功能项 | GPUI JSON 字段路径 & 命令 `op` | `windows/` 精确 C++ 类 / 成员 / 方法映射 |
| :--- | :--- | :--- | :--- |
| **N01** | 局域网发现与手动 IPv4/IPv6 直连 | `collaboration.{nearby[], scanning}`<br>`op="peer.scan"`, `"peer.manual"`, `"peer.connect"` | `AppState::ScanPeersNow()`、`AppState::ConnectPeerByDiscoveredIndex(idx)`；`"peer.manual"` 弹 `NativePrompt` 经 `LanScanner::IsValidHostAddress(ip)`（支持 IPv4 与 `fe80::%scope` IPv6）校验后调 `AppState::ConnectPeerByIp(ip)` |
| **N02** | 入站连接信任审批 | `collaboration.pending[]` (`["reject", "approve"]`)<br>`op="peer.approve"`, `"peer.reject"` | 读：`m_peerState.pendingTrust`（上升沿自动推送 `Present(SettingsSynergy)` 聚焦协同页）<br>写：`AppState::RespondPendingPeerTrust(bool allow)` |
| **N03** | 当前连接状态、链路介质与断开/重连 | `collaboration.{active[], status}`<br>`op="peer.disconnect"`, `"peer.reconnect"` | 读：`m_peerState.{paired, controlConnected, bulkConnected, activeLocalTransport, peerTransport, activeRttMs, lastError}`<br>写：`AppState::UnpairPeer()` 或重连当前信任槽 `SwitchToTrustedPeerSlot` |
| **N04** | 多历史信任主机槽位（最多 6 台） | `collaboration.trusted[]` (`["forget", "resumeSlot"]`)<br>`op="peer.resumeSlot"`, `"peer.forget"` | 读：`AppState::m_trustedPeerSlots`（`Config::LoadTrustedPeerSlots()`）<br>写：`AppState::SwitchToTrustedPeerSlot(slot)`、`AppState::RemoveTrustedPeerSlot(slot)` |
| **N05** | 自动重连与有线/直连无感升级 | 实时反映于 `active[].{link, detail}` | `PeerLink::Manager` 内置端点优先级排序（有线 IPv6 `fe80::` > 有线 `169.254.*` > 有线 LAN > Wi-Fi）与带内平滑升级 |
| **N06** | 共享显示器双向 DDC 接力切回/推走 | `collaboration.relay[]` (`["pull"]` / `["push"]`)<br>`op="peer.pull"`, `"peer.push"` | 读：`AppState::FindRelayPullBackCandidate(idx)`<br>写：`peer.pull` → `AppState::RelayDdcBackToLocal(idx)`（发 `0x12 DdcRelayRequest`）；`peer.push` → `AppState::SwitchDdcInput(peerAnchoredPort)` |
| **N07** | 异机独占屏幕自动软断开拓扑 | 反映于 `displays[].off` 与 `detail.status` | `OffHostDisconnect::Coordinator` + `AppState::ReconcileOffHostDisconnect()` + `SyncRustDisplaySyncDiagnostics()` |
| **N08** | **Windows 防火墙协同端口检测与单次 UAC 放行（专项）** | `collaboration.nearby` 底部按钮 `op="peer.network"` 及 `preferences.network` `op="pref.network"` | **无提权只读检测**：`MiDisplay::Firewall::AreMiDisplayFirewallRulesAllowed()`（`windows/FirewallHelper.h:340`，纯 COM `INetFwPolicy2` 核查入站 **UDP 49527, UDP 49530, TCP 49528–49529**，严禁调 `netsh.exe`！），状态缓存于 `AppState::m_firewallAllowed` / `m_firewallBusy`。<br>**一键修复**：`AppState::AllowFirewallRules()`（后台线程调 `InputServiceClient::AllowFirewallRules` 发起单次 UAC `MiDisplayInputService.exe --allow-firewall`，完成后刷新状态并自动 `ScanPeersNow()`） |
| **K01** | 软 KVM 跨屏开关、锁定当前屏与收回光标 | `collaboration.keyboard[]` (`"cross"`, `"cursor"`)<br>`op="peer.cross"`, `"peer.lock"`, `"peer.unlock"`, `"peer.reclaim"` | 读：`AppState::{KvmCrossingActive, KvmCursorLockedOnPeer, KvmPollingRateHz}`<br>写：`AppState::ToggleKvmCrossing()`、`AppState::ToggleKvmCursorLock()`、`AppState::ReclaimKvmCursor()` |
| **K02** | KVM 切换全局快捷键录制与重置（默认 `Ctrl+Alt+K`） | `keyboard` 行 `"shortcut"` (`["resetKey", "record"]` / `["stopKey"]`)<br>`op="peer.record"`, `"peer.stopKey"`, `"peer.resetKey"` | 录制时挂起 `GlobalHotkeys::Suspend()`，捕获按键后经 `SoftKvm::ValidateToggleHotkeyDetailed(modMask, vk)`（禁裸 `Esc`，需修饰键或 F1–F12）及与亮度快捷键/`Ctrl+V` 冲突校验，写入 `Config::SaveSoftKvmConfig` → `AppState::ReloadSoftKvmConfig()` → 恢复热键 |
| **K03–K05** | 1000Hz 共享输入、异构修饰键映射说明与切源焦点跟随 | `keyboard` 行 `"mapping"`, `"follow"`<br>`op="peer.follow"` | `SoftKvm::Engine`（`2.5ms` `WaitableTimer` + `"MIDS"` 自注入标记 + `RustSynergyBridge`）；`autoFollowDisplaySwitch` 读写 `Config::SaveSoftKvmConfig` → `ReloadSoftKvmConfig()` |
| **K06** | **`MiDisplayInputService.exe` 系统输入服务状态与提权引导（专项）** | 复用 `keyboard` 行 `"permission"`（白名单动作 `["permission", "check"]`）<br>`op="peer.permission"`, `"peer.check"` | 读 `SoftKvm::InputServiceStatus`（`installed`, `running`, `connected` [`\\.\pipe\MiDisplayInputService_S*`], `updateState`, `uipiBlockedHint`）与 `m_inputServiceBusy`：<br>• `connected` → `"运行中 · SYSTEM（支持 UAC / 任务管理器）"`；<br>• `updateState >= 2` → `"服务需更新版本"`，`peer.permission` 调 `AppState::UpdateInputService()`；<br>• 未安装/未运行 → `"未启用 · 遇到管理员窗口或 UAC 时受限"`（若 `uipiBlockedHint` 置位则高亮提示），`peer.permission` 调 `AppState::SetInputServiceEnabled(!installed)`（单次 UAC 安装/卸载服务）；`peer.check` 调 `RefreshInputServiceConnection()` |
| **K07–K08** | 连按 3 次 `Esc` 紧急收回 & 跨屏边缘辉光/拖拽徽章 | `collaboration.rs` 静态指引卡 + 托盘进程原生浮层 | `SoftKvm::Engine` 三击 `Esc` 检测器释放 `ClipCursor` 与按键清扫；`SoftKvm::CursorPortalOverlay`（Direct2D 分层穿透窗）驻留 `MiDisplay.exe` |
| **C01–C04** | 剪贴板与跨机文件粘贴开关、文本/PNG 历史（≤10 条）、远端文件索引（`Ctrl+V` / 粘贴默认目录 / 丢弃） | `collaboration.{sharing[], clipboard[]}`<br>`op="peer.sync"`, `"peer.copy"`, `"peer.clear"`, `"peer.paste"`, `"peer.discard"` | `AppState::SetClipboardSyncEnabled(bool)`；在 `ClipboardAndFileSync::Manager` 挂载 `onClipboardContentReceived` 维护最近 10 条 ≤2 MiB 历史（PNG 字节不进 JSON）；`AppState::PasteRemoteFilesToDefault()`、`AppState::DismissRemoteFileIndex()` |
| **F01–F08** | 默认接收目录、Win11 多标签资源管理器落点解析、双向拖拽、8 槽并发传输控制与悬浮胶囊 | `collaboration.{directory[], transfers[]}` + 原生 `TransferCapsuleHud`<br>`op="peer.open"`, `"peer.choose"`, `"peer.pause"`, `"peer.resume"`, `"peer.cancel"`, `"peer.dismiss"`, `"peer.reveal"` | `Config::DefaultPasteDirectory()`、`ClipboardAndFileSync::PickFolderDialog`、`AppState::{PauseFileTransfer, ResumeFileTransfer, CancelFileTransfer, DismissTransferCapsule}`、`ClipboardAndFileSync::OpenFolderAndSelectPath`（高亮选中已接收文件）；`TransferCapsuleHud` 挂载于 `MiDisplayUI.exe`，点击胶囊主体聚焦 GPUI 控制中心第 `6` 页（文件传输） |

#### 5.1.4 G6 — 跨设备音频混音器与 `rust-core` 同步状态映射（`A01`–`A15`）

> **⚠️ 双端主机列槽位硬性不变量**：GPUI `model::HOSTS` 固定定义为 `["Windows", "Mac"]`（`center.rs:483` 按 bit `0` = `"Windows"`、bit `1` = `"Mac"` 解释路由掩码 `bits`）。因此 Windows 端序列化 `audio.hosts` 时，**必须将本机 Windows 放入 `hosts[0]`（掩码 bit `0` = `1`），将对端 Mac（或第二台对端）放入 `hosts[1]`（掩码 bit `1` = `2`）**，且 `hosts` / `outputs` / `inputs` 中所有非 `master` 的 `Track.id` 必须全局非零且互不重复（通过 `Mixer::valid()` 校验）！

| 编号 | 功能项 | GPUI JSON 字段路径 & 命令 `op` | `windows/` 精确 C++ 类 / 成员 / 方法映射 |
| :--- | :--- | :--- | :--- |
| **A01–A02** | 快捷面板混音器显隐 & 矩阵/转盘视图切换（旧磁带模式无损映射为矩阵） | `audio.{visible, dial}`<br>`op="audio.show"`, `"audio.dial"` | `AppState::SetShowAudioMixerInPanel(bool)`；`AppState::SetAudioRouterViewMode(value == 1 ? 2 /*Dial*/ : 1 /*Matrix*/)`（读时 `Tape(0)` 映射 `dial=false`） |
| **A03–A05** | 折叠主输出摘要与一键静音、在线输出/输入列表（≤30）、断开单输出全部路由 | `audio.{master, outputs[], inputs[]}`<br>`op="audio.master"`, `"audio.disconnect"` | `AppState::BuildCombinedAudioCatalog()`（含 WASAPI 显示器扬声器自动绑定 BLE/ADB 或 DDC VCP `0x62`）；`HandleAudioMixerCommand` → `ToggleMasterOutputMute` / `DisconnectAllOutputRoutes` |
| **A06–A09** | 触点矩阵路由、监听转盘聚焦/旋钮增益/启用音源、主机音源增益与级联有效声学音量（含 `D05` 显示器硬件音量） | `outputs[i].{bits, active, volume, muted, effective[], hint}`, `hosts[0..1]`<br>`op="audio.route"`, `"audio.focus"`, `"audio.enable"`, `"audio.volume"`, `"audio.mute"` | `AudioMixer::StateReducer::ResolveEffectiveRoutedHosts` + `AudioMixer::ComputeCascadeGainSplit(...).effectiveAcousticPercent`；命令映射 `AudioUiOp::{ToggleOutputHostRoute, SelectFocusedOutput, SetOutputHostRoute, SetOutputVolume, ToggleOutputMute, SetHostVolume, ToggleHostMute}` |
| **A10–A11** | 麦克风单选、增益/静音与多主机接收分发 | `inputs[i].{active, volume, muted, bits}`<br>`op="audio.focus"`, `"audio.volume"`, `"audio.mute"`, `"audio.route"` | `AudioUiOp::{SelectActiveMic, SetMicVolume, ToggleMicMute, ToggleMicReceiver}` |
| **A12–A15** | 自动扬声器 AEC3（`bundled-aec3`）、虚拟麦检测重扫（VB-Cable/Voicemeeter/VAC）、媒体音量键接管（`WH_KEYBOARD_LL`）、耳机断连防社死保护 | `audio.{aec, processing, bridge, keys, tap}`<br>`op="audio.aec"`, `"audio.rescan"`, `"audio.keys"` | `AppState::SetAutoSpeakerAec(bool)`、`AppState::RescanVirtualMic()`、`Config::SetCaptureVolumeKeys(on)` + `TrayHost::SetCapture(on)`（Windows `WH_KEYBOARD_LL` 无需 TCC，`tap == keys && hookRunning`）；断连保护读取 `suspendedByDisconnect` 置 `hint = "耳机断连保护"` |
| **Core-Sync** | **`rust-core` 音频同步遥测与声学校准（§4.2 同构契约）** | `audio.sync: AudioSyncTelemetry`<br>`op="audio.calibrate"` | 从 `AudioMixerEngine` + `RustAudioSyncBridge`（`GetAudioEngineBackend()`、`MdCoreSnapshotPod`、`MediaChannel` `secureMedia`、`MediaClock`、`md_audio_start_chirp_calibration` / `md_audio_poll_calibration_result`）1:1 填充 |

#### 5.1.5 G7 — 物理毫米排列画布与原生实屏光学标尺校准映射（`L01`–`L09`）

| 编号 | 功能项 | GPUI JSON 字段路径 & 命令 `op` | `windows/` 精确 C++ 类 / 成员 / 方法映射与必修差异点 |
| :--- | :--- | :--- | :--- |
| **L01–L02** | 毫米工作区画布、**12 mm 吸附**、**重叠拒绝**与**单步撤销** | `layout.{tiles[], undo}`<br>`op="layout.move"` (`value=(dx_u16<<16)\|dy_u16`), `op="layout.undo"` | 在 `bridge_arrangement.hpp` 实现与 Mac `Arrangement.swift:62-92` 完全一致的几何纯函数：**12.0 mm 边缘/中线吸附 + 重叠面积 `> 0.01 mm` 直接拒绝并返回 `result="layoutDenied"`**（注意：旧 `SettingsWindow` 会推开重叠块，GPUI G7 规范要求严禁重叠且支持 1 步 `undo` 栈）；通过 `AppState::ApplyCanvasUnifiedLayout(edited, /*applyToSystem=*/true)` 落盘 Win32 CCD 并同步对端（CCD 返回 `false` 时回滚草稿并返回 `"layoutDenied"`） |
| **L03–L05** | 物理对角线尺寸覆盖（5–200 英寸 / 恢复 EDID）、异构 PPI 跨屏坐标重映射（`LocalSeamWarp`）、单屏/全屏识别卡 | `tools.inches`, `layout.{warp, recommended}`<br>`op="inches"`, `"layout.warp"`, `"identify"`, `"layout.identify"` | `Config::SetManualDiagonalInches` → `AppState::ReloadManualDisplaySizes()`；`AppState::SetLocalSeamWarpEnabled(bool)`；识别卡通过 `MiDisplayUI.exe` 内的精简 `VolumeHud` 在目标物理屏（或全屏遍历）居中弹出 `ShowDisplayIdentify` 浮层 |
| **L06–L09** | 校准多入口触发、原生 `ScreenCalibrationOverlay` 实屏标尺、**完成提交 vs 取消/`Esc` 整轮无损回滚** | `layout.{available, active, initiator}`<br>`op="layout.start"`, `"layout.finish"`, `"layout.cancel"` + 物理 `Esc` | 复用托盘进程原生 Direct2D `Calibration::ScreenCalibrationOverlay`（开始校准时自动收起 GPUI 快捷面板/HUD/横幅）。<br>**⚠️ 必修行为对齐（L08 整轮回滚）**：当前 `windows/AppState.cpp:10255-10268` 的 `HandleCalibrationEscExit()` 仅丢弃未松手的当前拖拽并调用 `FinishScreenCalibration()`，保留了同会话内先前已松手的位移！**M3-Win Wave 1 必须在 `AppState::SetScreenCalibration(true)` 入口快照 `m_calibrationEntryLayout = m_peerConfig.unifiedLayout` 与初始活跃显示器 `stableKey` 集合；新增 `AppState::CancelScreenCalibration(reason)` 并将 `HandleCalibrationEscExit()` 与 `op="layout.cancel"` 统一路由至该函数**：核验屏幕未发生物理拔插后，恢复 `m_calibrationEntryLayout` 至本地 CCD 与 `Config::SavePeerUnifiedLayout`，向对端广播恢复后的 `0x11` 布局与 `0x14 abort_safety/user_cancel`，并同步调用 `RustSynergyBridge` 的校准 `cancel`！ |

#### 5.1.6 G8 — 系统设置、亮度快捷键录制、通知/HUD、自动更新与诊断日志映射（`S01`–`S11`）

| 编号 | 功能项 | GPUI JSON 字段路径 & 命令 `op` | `windows/` 精确 C++ 类 / 成员 / 方法映射 |
| :--- | :--- | :--- | :--- |
| **S01–S03** | Windows 系统权限状态（输入服务/蓝牙/防火墙）、开机自启（`HKCU\...\Run`）、隐藏 Mac 专属 Dock 项 | `preferences.{access, bluetooth, network, approval, login, loginError}`<br>`op="pref.access"`, `"pref.bluetooth"`, `"pref.network"`, `"pref.refresh"`, `"pref.login"` | `Startup::IsEnabled()` / `Startup::SetEnabled(bool)`（失败写入 `loginError`）；`pref.access` 联动 `SetInputServiceEnabled`；`pref.bluetooth` 打开 `ms-settings:bluetooth`；`pref.network` 联动 `AllowFirewallRules()` |
| **S04 & S06** | 亮度热键开关、控制目标（跟随鼠标/跟随面板/全部在线屏/指定屏）与 3 秒长按软息屏 | `preferences.{brightness, tap, targets[], selected}`<br>`op="pref.brightness"`, `"pref.target"` | `Hotkeys::HotkeyConfig::brightnessTarget`（`Config::LoadHotkeys` / `SaveHotkeys` → `AppState::ReloadHotkeyConfig()`）；长按亮度减 3 秒经 `BrightnessScreenOffStateMachine` 驱动 `VolumeHud` 倒计时环并执行硬件背光 `0` / Gamma / 遮罩软息屏 |
| **S05** | **Windows 增加亮度 / 减少亮度自定义全局快捷键录制（专项）** | `preferences.{brightnessUpKey, brightnessDownKey}`（`#[cfg(windows)]` 新增）<br>`op="pref.recordBrightnessUp"`, `"pref.clearBrightnessUp"`, `"pref.recordBrightnessDown"`, `"pref.clearBrightnessDown"` | 对应 `Hotkeys::HotkeyAction::BrightnessUp (4)` 与 `BrightnessDown (5)`（`windows/GlobalHotkeys.h/.cpp` & `HotkeyConfig.h`）：录制期间挂起 `GlobalHotkeys::Suspend()`，在 `MiDisplayUI.exe` 捕获组合键（`F1–F24` 允许单键，其余键要求含 `Ctrl`/`Alt`/`Win`），经 `HotkeyBinding::MakeValid(vk, mods)` 与 KVM 热键冲突检查后写 `Config::SaveHotkeys` → `AppState::ReloadHotkeyConfig()`；若 `GlobalHotkeys::RegistrationStatus()` 返回 OS 占用冲突，在 `preferences.feedback` 明确提示 |
| **S07** | 无焦点音量/亮度 HUD、桌面通知横幅与校准/锁屏抑制 | `preferences.{hud, files, devices, level, banner}`<br>`op="pref.hud"`, `"pref.files"`, `"pref.devices"`, `"pref.preview"`, `"pref.test"` | 常规音量/亮度调节填充 `preferences.level` + `Present(View::Hud)`（由 GPUI role `3` 点击穿透窗在目标显示器底部居中展示 1.55s）；设备连接/文件送达/切源未确认填充 `preferences.banner` + GPUI role `16` 右下角通知窗（4.8s）；校准激活（`screenCalibrationActive`）或 `WTS_SESSION_LOCK` 锁屏期间严格抑制通知脱敏 |
| **S08–S10** | 版本展示、检查更新、BCrypt SHA-256 + PE 校验、取消下载与免卸载静默覆盖升级 | `preferences.{version, update, action}`<br>`op="pref.check"`, `"pref.install"`, `"pref.cancel"` | `MiDisplay::Updater::CheckForUpdates(MIDISPLAY_VERSION_STR)` → `DownloadAndVerifyUpdate`（强制校核 `SHA256SUMS.txt` BCrypt SHA-256 与 `'MZ'` PE 头，不匹配立即删包中止）→ `LaunchSilentUpgradeAndExit`（脱离拉起 `Setup.exe /VERYSILENT ... /LAUNCHAFTERINSTALL` 并触发 `PrepareForShutdown()` 恢复全部屏幕后优雅退出） |
| **S11** | 脱敏滚动诊断日志（开关 Debug、查看体积、打开目录、合并导出、清空）+ `EngineDiagnostics` | `preferences.{debug, size, feedback, engine}`<br>`op="pref.debug"`, `"pref.logs"`, `"pref.export"`, `"pref.clear"` | `MiDisplay::AppLogger::Shared()`（`SetDebugEnabled`、`TotalLogSizeBytes`、`LogDirectory`、`ExportCombinedLog` 附带 `ReadRuntimeDiagnosticSummary()` 头部、`ClearLogs`） |

---

### 5.2 退役旧 WinUI 3 前端、纯 Win32 浮层归属与构建打包精确改造方案

#### 5.2.1 彻底移除的 12 个旧版 WinUI 3 C++ 源文件与 NuGet 依赖（削减 ~815 KB 源码与 ~60+ MB 运行时 DLL）

1. **从 `windows/MonitorSwitch.vcxproj` 移除并删除以下 12 个纯命令式 WinUI 3 文件**：
   - `windows/App.h`、`windows/App.cpp`
   - `windows/MainWindow.h`、`windows/MainWindow.cpp`
   - `windows/SettingsWindow.h`、`windows/SettingsWindow.cpp`
   - `windows/ContextMenuWindow.h`、`windows/ContextMenuWindow.cpp`
   - `windows/AudioMixerDeckControl.h`、`windows/AudioMixerDeckControl.cpp`
   - `windows/AudioRouterThumbnails.h`
   - `windows/LiquidGlass.h`
2. **精确裁剪 `windows/MonitorSwitch.vcxproj` 的 NuGet 包与属性**：
   - **移除**：`<PackageReference Include="Microsoft.WindowsAppSDK.WinUI" ... />`、`<PackageReference Include="Microsoft.Windows.SDK.BuildTools" ... />` 以及 `<WindowsAppSDKSelfContained>`、`<WindowsAppSdkUndockedRegFreeWinRTInitialize>`、`<WebView2UseWinRT>` 属性；
   - **⚠️ 必须保留**：**`<PackageReference Include="Microsoft.Windows.CppWinRT" Version="2.0.250303.1" />`** 与链接库 `windowsapp.lib`（`windows/BleClient.cpp` 依赖其生成系统原生 `<winrt/Windows.Devices.Bluetooth.*.h>` GATT 头文件投影；该包纯编译期头文件生成，不产出任何第三方附加 DLL，空闲 `0` 内存开销）；
   - **必须保留**：`<DelayLoadDLLs>dbghelp.dll;d2d1.dll;dwrite.dll;%(DelayLoadDLLs)</DelayLoadDLLs>` 与 `Release|x64` 的 `MultiThreadedDLL`（`/MD`）。
3. **精简 `main.cpp`、`pch.h` 与 `UiTheme.h`**：
   - `windows/main.cpp`：删除 `--ui ` WinUI 3 子进程分支、`App.h`、`LoadLibraryExW(L"Microsoft.WindowsAppRuntime.dll")` 与 `Microsoft::UI::Xaml::Application::Start`，仅保留 `Crash::Install(); return RunTray();`；
   - `windows/pch.h`：删除 `#include <winrt/Microsoft.UI*.h>` 及 `#undef GetCurrentTime`，保留 `<winrt/Windows.Foundation*.h>` 与 `<winrt/Windows.Devices.*>` 供 `BleClient.cpp` 使用；
   - `windows/UiTheme.h`：删除 `#include <winrt/Microsoft.UI.Xaml.Media.h>` 与 `Ui::Brush(...)` 辅助函数，保留纯 `COLORREF`/ARGB 常量供纯 D2D `VolumeHud.cpp` 使用。

#### 5.2.2 双进程（`MiDisplay.exe` ⇄ `MiDisplayUI.exe`）生命周期、原生浮层归属与构建打包改造步骤

1. **进程归属与生命周期（`windows/TrayHost.cpp` & `ui-gpui/windows/host.cpp`）**：
   - **托盘宿主 `MiDisplay.exe`**：持有单实例互斥体 `Local\MiDisplay.Tray.SingleInstance`、系统托盘图标与**纯 Win32 `HMENU` 右键菜单**（启用并扩展 `TrayIcon::ShowContextMenu()`：打开快捷面板、打开控制中心、刷新显示器、开启/锁定跨屏输入、正在校准时显示「完成校准」、退出，移除原 `ContextMenuWindow` 钩子）、`ScreenCalibrationOverlay`、`CursorPortalOverlay`、`AlphaDimmingOverlay`。
   - **启动与保活 `MiDisplayUI.exe`**：`TrayHost::StartUi()` 以 `/SUBSYSTEM:WINDOWS` 无控制台方式拉起同目录 `MiDisplayUI.exe --gpui <trayPid> <trayHwnd>`；`MiDisplayUI.exe` 注册 `CreateThreadpoolWait` 监听父托盘进程句柄（托盘被强杀时 UI 子进程 0ms 同步退出，通过 `TrayMemory.ps1` Phase 3 孤儿进程检查！）；初始化完成后发 `TrayProtocol::Ready`（15s 超时保护），常驻隐藏以实现 `< 30ms` 瞬时呼出面板，运行满 5s 后若意外退出由 `TrayHost::CollectUi()` 自动拉起。
2. **`ui-gpui/windows/build.ps1` 正式化产出 `MiDisplayUI.exe`**：
   - 编译 `ui-gpui`（`--release --locked --target x86_64-pc-windows-msvc`，由 `gpui_renderer_d3d11/build.rs` 自动调 Windows SDK `fxc.exe` 编译 HLSL 着色器）；
   - 解析 `cargo.jsonl` 提取 `gpui.lib`（`RT_MANIFEST #1` 资源对象），以 `cl.exe /nologo /std:c++20 /EHsc /utf-8 /MD /W4 /O2` 编译 `host.cpp` + `TransferCapsuleHud.cpp` + `VolumeHud.cpp`（嵌入应用图标资源），链接 `midisplay_gpui.lib` + `/SUBSYSTEM:WINDOWS` + `/MANIFEST:NO <gpui.lib>`，直接输出至 **`windows\build\Release\MiDisplayUI.exe`**，并拷贝 `ui-gpui\assets\fonts\OFL.txt` → `windows\build\Release\NotoSansSC-OFL.txt`（注意：`NotoSansSC-{400,500,600}.ttf` 已在 Windows 编译期静态嵌入 `MiDisplayUI.exe`，无需散落外部 `.ttf` 文件，但必须随包附带 `NotoSansSC-OFL.txt` 与 `THIRD_PARTY_LICENSES.md`）。
3. **`windows/build.ps1`、`windows/package.ps1`、`windows/installer/MonitorSwitch.iss` 与冒烟脚本更新**：
   - `windows/build.ps1`：按序构建 ① `scripts/build-rust-core-windows.ps1`（`midisplay_core.lib`）→ ② `MonitorSwitch.vcxproj`（`MiDisplay.exe`）→ ③ `MiDisplayInputService.vcxproj`（`MiDisplayInputService.exe`，零改动）→ ④ `ui-gpui/windows/build.ps1`（`MiDisplayUI.exe`，支持 `-SkipGpuiUi` 仅用于极速单测隔离，默认全编）。
   - `windows/package.ps1`：将 `$required` 必备产物校验列表中的 `'Microsoft.ui.xaml.dll'`、`'Microsoft.UI.Xaml.Controls.pri'` 替换为 **`'MiDisplayUI.exe'`** 与 **`'NotoSansSC-OFL.txt'`**（保留 `'MiDisplay.exe'`、`'MiDisplayInputService.exe'`、`'adb.exe'`、`'AdbWinApi.dll'`、`'AdbWinUsbApi.dll'`、`'Assets\MiDisplayBLE.apk'`、`'LICENSE'`、`'THIRD_PARTY_LICENSES.md'`）。
   - `windows/installer/MonitorSwitch.iss`：因其采用 `{#SourceDir}\*` 通配打包且 `CloseApplicationsFilter=*.exe,*.dll` + `WM_CLOSE` 优雅关闭 `MiDisplayTrayWindow`（自动联动关闭子进程 `MiDisplayUI.exe`），无需硬编码 DLL；补充 `[InstallDelete]` 清理旧版覆盖升级遗留的 `Microsoft.ui.xaml.dll`、`Microsoft.WindowsAppRuntime*.dll`、`*.pri`、`*.xbf` 与 `Microsoft.UI.Xaml` 旧目录，避免老用户覆盖升级后安装目录残留 60 MB 死文件！
   - `windows/tests/TrayMemory.ps1` & `windows/tests/InstallerSmoke.ps1`：
     - `TrayMemory.ps1`：`Wait-ForUi` 改为匹配 `MiDisplayUI` 进程；窗口探测对齐 GPUI 控制中心标题 `"MiDisplay"` 与窗口类名；**严格保留托盘进程 `MiDisplay.exe` `WorkingSetPrivate -lt 15MB` 且零加载 `d3d11.dll`/`Microsoft.UI.Xaml.dll` 断言**，同时打印 `MiDisplayUI.exe` 及双进程合计私有工作集指标。
     - `InstallerSmoke.ps1`：移除 `'Microsoft.ui.xaml.dll'` 存在性断言，改为校验 `'MiDisplayUI.exe'` 存在且启动后 `Ready` 握手日志正常。
   - `.github/workflows/release-windows.yml`：在 `windows-2022` 任务中同时安装 `stable` 与 `1.100.1`（`targets: x86_64-pc-windows-msvc`），验证 `fxc.exe` 可用，跑通完整构建、全部 C++ 单测（含便携桥接单测）、`TrayMemory.ps1` 与 `InstallerSmoke.ps1`，并更新便携 `.zip` 内容校验清单（检查 `MiDisplayUI.exe`）。

---

### 5.3 M3-Win 内部 Wave 1 ~ Wave 4 互斥写集拆解方案

M3-Win Lead 严格按以下 **4 个串行 Wave（Wave 内可再按互斥子模块并行 2 个 Worker）** 推进，前 3 个 Wave 在 Mac 本机即可用 `clang++ -std=c++20 -Wall -Wextra -Werror` 100% 编译单测闭环，Wave 4 统一推送云端 `windows-2022` 真实 MSVC 编译与冒烟验绿：

| Wave | 核心交付范围 | 严格写集边界（互不踩踏） | 本 Wave 必过验收命令 |
| :--- | :--- | :--- | :--- |
| **Wave 1**<br>（G4 显示管理 + G7 排列与校准回滚） | 填充 `D04/D06/D08/D11–D27` 与 `L01–L09`（12mm 吸附、重叠拒绝、撤销栈、修复 `AppState::CancelScreenCalibration` / `HandleCalibrationEscExit` 整轮基线回滚） | `ui-gpui/windows/bridge_displays.hpp`<br>`ui-gpui/windows/bridge_arrangement.hpp`<br>`windows/AppState.h` & `windows/AppState.cpp`（仅显示/校准新增接口）<br>`ui-gpui/windows/tests/test_wave1_displays_layout.cpp` | Mac `clang++ -std=c++20 -Wall -Wextra -Werror` 跑通 `bridge_protocol_tests` + `test_wave1_displays_layout` + `./scripts/test-windows-portable-macos.sh` |
| **Wave 2**<br>（G5 协同/KVM/文件 + `N08` 防火墙 + `InputService`） | 填充 `N01–N08`、`K01–K08`、`C01–C04`、`F01–F08`（含 `FirewallHelper` 状态/放行、`InputServiceClient` 状态/升级/UIPI 引导、KVM 热键录制、10 条剪贴板历史、8+20 传输槽） | `ui-gpui/windows/bridge_collaboration.hpp`<br>`windows/ClipboardAndFileSync.h/.cpp`（仅历史回调钩子）<br>`ui-gpui/windows/tests/test_wave2_collaboration.cpp` | Mac `clang++ -std=c++20 -Wall -Wextra -Werror` 跑通 `test_wave2_collaboration` + `./scripts/test-windows-portable-macos.sh` |
| **Wave 3**<br>（G6 音频 + `rust-core` 同步遥测 + G8 设置 + `S05` 亮度热键） | 填充 `A01–A15` + `AudioSyncTelemetry`（锁定 `hosts[0]=Win, hosts[1]=Mac`）与 `S01–S11` + `EngineDiagnostics`（含 `ui-gpui/src/center/preferences.rs` Windows `S05` 亮度加减热键行） | `ui-gpui/windows/bridge_audio.hpp`<br>`ui-gpui/windows/bridge_preferences.hpp`<br>`ui-gpui/src/center/preferences.rs`<br>`ui-gpui/windows/tests/test_wave3_audio_prefs.cpp` | Mac `clang++ -std=c++20 -Wall -Wextra -Werror` 跑通 `test_wave3_audio_prefs` + `(cd ui-gpui && cargo test --locked)` + Mac `./build.sh` 不破损 |
| **Wave 4**<br>（退役旧 WinUI 3 + `TrayHost` 接线 + 打包与云端 `windows-2022` 验绿） | 删除 12 个旧 WinUI 3 文件，清理 `MonitorSwitch.vcxproj`/`main.cpp`/`pch.h`/`UiTheme.h`，接通 `TrayHost.cpp` ⇄ `MiDisplayUI.exe`（`host.cpp` + `native_dialogs_win32.hpp` + `TransferCapsuleHud` + `VolumeHud` + 原生 `HMENU`），更新 `build.ps1`/`package.ps1`/`MonitorSwitch.iss`/`TrayMemory.ps1`/`InstallerSmoke.ps1`/`release-windows.yml` | `windows/MonitorSwitch.vcxproj`, `windows/main.cpp`, `windows/pch.h`, `windows/UiTheme.h`, `windows/TrayHost.cpp`, `windows/TrayIcon.cpp`, `windows/TrayProtocol.h`（删除 12 个旧 WinUI 文件）<br>`ui-gpui/windows/host.cpp`, `ui-gpui/windows/native_dialogs_win32.hpp`, `ui-gpui/windows/build.ps1`<br>`windows/build.ps1`, `windows/package.ps1`, `windows/installer/MonitorSwitch.iss`, `windows/tests/{TrayMemory,InstallerSmoke}.ps1`, `.github/workflows/release-windows.yml` | 推送临时分支 `origin/ci/m3-win-gpui-verify`，运行 `gh workflow run release-windows.yml -R mokeryes/MiDisplay --ref ci/m3-win-gpui-verify` 并 `gh run watch --exit-status` **100% 绿灯**（`TrayMemory.ps1 < 15 MiB` 通过），随后删临时远端分支 |

---

## 第 6 章：M4（`dual-platform-gate`）总门禁、合规与自动出包流程（`§M4`）

### 6.1 异构 L4 全量只读代码与安全终审清单

M4 启动后首先运行 `herdr-quota-check.sh --pretty` 选择只读 `--mode plan` L4 专家（绿/黄区用 `claude-opus-5-5-medium`，红区用 `gemini-4-carbon-high`）对 `dev..feat/gpui-rust-core` 全量 diff 执行终审，以下任一项存在 P0/P1 缺陷必须当场修复清零：
1. **双端 JSON 协议 100% 同构性**：Mac `macos/Sources/GPUI/*.swift` 与 Windows `ui-gpui/windows/bridge_*.hpp` 对 `Snapshot`（含 `AudioSyncTelemetry`、`EngineDiagnostics`、`hosts[0]=Win / hosts[1]=Mac`、所有 `Track.id` / `Screen.key` / `Tile.id` 非零唯一）和全部 `op` 命令/`ack`/`result` 语义零偏差，128 KiB 超限优雅置 `overflow: true` 无截断崩溃。
2. **FFI 与并发安全**：`core-rs` 86 个导出与 `ui-gpui` 导出均无跨 FFI panic UB、音频 RT 回调零锁/零分配、单调时钟全链路统一 `mach_continuous_time()` / `QueryPerformanceCounter`。
3. **macOS 红线核查**：`build.sh` 先签 `adb` 再以 `subject.OU` DR 签主包、无 `--deep` 叠加 `-r`、`codesign -dr -` 零 `cdhash`、应用内更新与 `SIGTERM` 100% 触发 `send(6)` 恢复软关闭屏幕、`macos-ci.yml` / `release.yml` 未恢复自动触发。
4. **Windows 红线核查**：`windows/service/` `git diff dev..HEAD -- windows/service/` 为空（**0 行改动**）、全链路 `/MD`、无任何 `cmd.exe`/`netsh.exe`/`schtasks.exe` 调用、`MiDisplay.exe` 零加载 `d3d11.dll` / WinUI DLL 且空闲私有工作集 `< 15 MiB`。

---

### 6.2 Mac 本机全量门禁与性能/稳定性复测基线

在 Mac 本机依次执行并全部记录实测输出至 `docs/gpui/M4-VERIFICATION-REPORT.md`：

```bash
# 1. Rust 双工作区与组合静态库全量单测 + 97 符号 nm 门禁
(cd core-rs && cargo test --workspace --locked --features bundled-aec3,bundled-opus)
(cd ui-gpui && cargo test --locked)
./scripts/build-rust-mac-bundle.sh arm64 x86_64

# 2. Swift Core 单测、Windows 便携 C++20 单测与跨语言真实进程互操作测试
./test.sh
./scripts/test-windows-portable-macos.sh
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -I ui-gpui/windows ui-gpui/windows/tests/bridge_protocol_tests.cpp -o build/bridge_protocol_tests && ./build/bridge_protocol_tests
./scripts/test-rust-interop.sh

# 3. Universal 通用正式包构建、双架构 lipo、严格验签与免重授权 DR 校验
./build.sh
lipo -archs build/MiDisplay.app/Contents/MacOS/MiDisplay          # 必须精确包含 x86_64 与 arm64
codesign --verify --deep --strict build/MiDisplay.app             # 必须 0 退出码
codesign -dr - build/MiDisplay.app 2>&1 | tee build/dr-check.txt  # 稳定证书下必须含 subject.OU 且 ! grep -q cdhash

# 4. 免卸载 .pkg 安装包构建与属性核验
./scripts/package-pkg.sh
```

- **性能与生命周期必测门禁（本机实测，禁止跳过）**：
  1. **10 分钟隐藏静置采样**：验证 `hidden_render_count == 0`、10 分钟累计 CPU `< 1.5s`、中断唤醒 `< 1,500` 次、系统菜单栏麦克风橙点不亮；
  2. **连续 10 次「优雅退出 → 立即重开」压测**：`10/10` 全部成功驻留并写出启动日志，`0` 次空退；
  3. **覆盖升级与故障回滚演练**：验证 `./install.sh` 原子覆盖与备份回滚脚本分支完整有效。

---

### 6.3 Windows 云端 `windows-2022` 自动验证与产物回传流程

M4 将全部代码与许可文档合入本地 `feat/gpui-rust-core` 后，执行标准云端出包与产物取回命令：

```bash
# 1. 推送统一集成特性分支到远端（严禁触碰 main 与 dev，严禁打 tag！）
git push -u origin feat/gpui-rust-core

# 2. 触发云端 ubuntu-latest (固定密钥签名 APK) + windows-2022 (MSVC /MD + GPUI + Setup.exe + .zip + TrayMemory < 15 MiB)
gh workflow run release-windows.yml -R mokeryes/MiDisplay --ref feat/gpui-rust-core

# 3. 锁定刚触发的 workflow run-id 并实时等待全绿
RUN_ID="$(gh run list -R mokeryes/MiDisplay --workflow release-windows.yml --branch feat/gpui-rust-core --limit 1 --json databaseId --jq '.[0].databaseId')"
gh run watch "$RUN_ID" -R mokeryes/MiDisplay --exit-status

# 4. 将云端编译通过的 Windows 安装包 (Setup.exe) 与便携包 (.zip) 下载到本机供用户 M5 拷贝实测
rm -rf build/windows-ci-artifacts
gh run download "$RUN_ID" -R mokeryes/MiDisplay -D build/windows-ci-artifacts
ls -lh build/windows-ci-artifacts/
```

---

### 6.4 `THIRD_PARTY_LICENSES.md` 终局完整登记矩阵

M4 必须核验根目录 `THIRD_PARTY_LICENSES.md` 完整包含以下 **7 类组件版权与许可证声明**，且同时打入 macOS `MiDisplay.app/Contents/Resources/THIRD_PARTY_LICENSES.md` 与 Windows 安装目录 / 便携包根目录：

| # | 组件名称与路径 | 许可证类型 | 必含版权与合规要素 |
| :--- | :--- | :--- | :--- |
| 1 | **MonitorSwitch** & **Mimonitor_Toolbox**（上游基础项目） | `MIT` | 保留原始 `Copyright (c) 2026 MonitorSwitch Contributors` 全文与上游仓库链接 |
| 2 | **Android SDK Platform-Tools (`adb`)**（含 `AdbWinApi.dll`, `AdbWinUsbApi.dll`） | `Apache-2.0` | Google LLC / AOSP 版权声明与 Apache-2.0 标准声明块 |
| 3 | **Acoustic Echo Cancellation Core (`third_party/webrtc_aec3`)** | `BSD-3-Clause` | `Copyright (c) 2026 MiDisplay Contributors` 及 BSD-3-Clause 条款引用 |
| 4 | **Opus Audio Codec Subset (`third_party/libopus`, v1.5.2 CELT)** | `BSD-3-Clause` | **全文附上** `third_party/libopus/LICENSE` 中的多方版权声明（Xiph.Org, Skype, Octasic, Jean-Marc Valin, CSIRO, Mozilla, Amazon 等）、三款免责正文及 Xiph/Microsoft/Broadcom IETF 专利许可 URL |
| 5 | **Zed GPUI Framework (`gpui = 0.3.0`, `gpui_platform = 0.3.0`)** | `Apache-2.0` | Zed Industries, Inc. (`https://github.com/zed-industries/gpui`) Apache-2.0 版权与许可证声明 |
| 6 | **Noto Sans SC Font (`ui-gpui/assets/fonts/NotoSansSC-*.ttf`)** | `SIL OFL-1.1` | Google LLC `Noto` 版权声明与 SIL Open Font License 1.1 说明（Windows 随包额外放置完整 `NotoSansSC-OFL.txt`；macOS 生产包使用系统原生字体无需打入 `.ttf`） |
| 7 | **Rust Static Crate Dependencies (`core-rs` & `ui-gpui`)** | `MIT` / `Apache-2.0` / `BSD-2/3-Clause` / `ISC` / `Zlib` / `Unicode-3.0` / `MPL-2.0`*(核查无强传染 GPL)* | 依据 `core-rs/deny.toml` 与 `python3 ui-gpui/dependencies.py` 生成的最新 `docs/gpui/dependencies.csv` 汇总登记静态链接第三方 crate 许可类别（若含 `MPL-2.0` 纯未修改依赖如 `option-ext` / `webpki-roots` 等，按 MPL-2.0 §3.1/§3.2 注明上游 crates.io 源码获取链接） |

> **M4 终局红线**：M4 完工后**止步于 `feat/gpui-rust-core` 分支**，严禁自动合并进 `dev` 或 `main`，严禁修改 `VERSION.txt` 或推送任何 `v*` 标签！

---

## 第 7 章：M5 双端真机联调清单（交付用户执行的精简验收表）（`§M5`）

> **诚实报告铁律**：云端 `windows-2022` 无物理 GPU 交互桌面、无真实 Redmi G Pro 27U 蓝牙/DDC 显示器、无双机物理局域网与麦克风扬声器环路。**以下 M5 清单必须由用户在「真实 Mac + 真实 Windows 电脑 + 真实外接显示器」上亲自签收，严禁任何自动化 Agent 虚报以下真机项已通过！**

### 7.1 用户 5 分钟双机真机实测签收表

1. **安装、覆盖升级与权限免重授（~1 分钟）**
   - [ ] **Mac**：在已安装旧版 `/Applications/MiDisplay.app` 的 Mac 上直接安装 `build/MiDisplay-<ver>-macOS.pkg`（或运行 `./install.sh`），确认旧进程自动优雅退出、无需重开「设备控制和数据访问（辅助功能）」权限即可直接拦截热键与跨屏控制；菜单栏麦克风橙色指示点处于**熄灭**状态。
   - [ ] **Windows**：在已安装旧版 WinUI 3 版 MiDisplay 的 Windows 电脑上直接运行 `build/windows-ci-artifacts/.../MiDisplay-<ver>-Windows-x64-Setup.exe`，确认无需卸载直接覆盖升级成功，旧 WinUI DLL 被干净清理，任务管理器中同时仅存在 `MiDisplay.exe`（托盘）+ `MiDisplayUI.exe`（界面）+ `MiDisplayInputService.exe`（如已启用服务），Windows Defender **0 弹窗 / 0 隔离**。

2. **双端 GPUI 界面一致性、显示控制与校准回滚（~1.5 分钟）**
   - [ ] **快捷面板与控制中心**：双端左键点托盘/菜单栏秒开 GPUI 快捷面板（外点自动收起，右键弹原生快捷菜单），切换 Liquid Glass / 新拟态与深浅色主题实时生效且重启持久化。
   - [ ] **亮度 / 对比度 / 切源 / 软关闭**：拖动亮度与对比度滑杆丝滑跟手且屏幕底部弹出无焦点点击穿透 HUD；切换 HDMI/DP/USB-C 输入源及「多屏同步切源」正常；在 Windows 控制中心录制自定义「亮度加/亮度减」快捷键（S05）并长按亮度减 3 秒验证倒计时软息屏与按键唤醒。
   - [ ] **实屏光学标尺与 `Esc` 整轮回滚（L07/L08）**：在「排列与校准」页启动实屏校准，跨屏拖动蓝边接缝松手 1~2 次后按物理 **`Esc` 键（或点取消）**，验证双机所有屏幕原点与接缝 **100% 还原到进入校准前的初始状态**；再次启动校准调整后点顶部「完成」胶囊，验证跨屏鼠标穿屏位置精准对齐且持久化。

3. **跨机对称软 KVM、UAC 穿透与 `v3` 并行文件传输（~1.5 分钟）**
   - [ ] **防火墙与输入服务（N08/K06）**：Windows 控制中心正确显示防火墙端口状态与 `MiDisplayInputService`（`SYSTEM`）运行态；双机自动发现连接后，鼠标在 Mac ⇄ Windows 接缝间 1000Hz 无卡顿穿屏，在 Windows 侧打开**任务管理器 / UAC 提权窗口**仍可由 Mac 键鼠顺畅操控；连按 **3 次 `Esc`** 立即紧急收回光标。
   - [ ] **剪贴板与 `v3-blake3-lz4` 文件流**：双向复制文字与截图秒同步（控制中心可查看最近 10 条记录并重复制）；从一端直接跨屏幕边缘拖拽多文件/文件夹到另一端桌面或资源管理器/访达窗口，双端弹出原生并行文件传输胶囊（暂停/继续/取消/完成后在访达或资源管理器中高亮定位均正常），通用设置诊断区显示 `transferProtocol = v3-blake3-lz4`。

4. **跨机 `rust-core` 零回声同步音频与声学校准（~1 分钟）**
   - [ ] **矩阵/转盘路由与 `mda2-aead-v1` 音频流**：在快捷面板矩阵或监听转盘将 Windows 系统音频同时路由至本机与 Mac 扬声器（Solo 切 Sync 模式），验证音频页显示 `rustSyncV3 · AEAD 加密 · PCM16/Opus` 与亚毫秒级同步误差，双端同播无回声/无爆音，调节硬件音量键 HUD 不抢焦点；点击「声学延迟校准」可正常跑完 20ms Chirp 测量；拔下耳机触发防社死自动静音。

---

### 7.2 关键运行指标签收红线

| 观测维度 | 达标红线 | 实测核验方式 |
| :--- | :--- | :--- |
| **Windows 托盘常驻内存** | `MiDisplay.exe` 私有工作集 **`< 15 MiB`**，且模块列表不含 `d3d11.dll` / `Microsoft.UI.Xaml.dll` | 任务管理器「详细信息 → 专用工作集」或运行 `pwsh windows/tests/TrayMemory.ps1` |
| **macOS 隐藏静置功耗** | 面板与控制中心关闭静置 10 分钟：CPU 占用 **`< 0.3%`**（累计 `< 1.5s`），中断唤醒 **`< 1,500` 次**，麦克风指示灯不亮 | `活动监视器 → 能耗 / CPU（唤醒次数）` |
| **退出与重开可靠性** | 双端在存在软关闭/异机软断开副屏时退出应用，**副屏 100% 自动恢复点亮**；退出后立即重开 **10/10 零空退** | 手动在软关屏态点「退出」并立即双击应用图标 |
| **排障逃生阀验证（仅当真机遇协议异常时使用）** | 设置 `MIDISPLAY_AUDIO_BACKEND=legacy` / `MIDISPLAY_KVM_BACKEND=legacy` / `MIDISPLAY_TRANSFER_ENGINE=legacy` 重启可秒级切回旧协议栈定位问题 | 终端带环境变量启动对照 |

### 7.3 M5 真机签收通过后的主干收口标准动作

当用户完成 §7.1 双机实测并确认签收后，由主控会话执行终局收口：
1. 将 `feat/gpui-rust-core` 以 `git merge --no-ff feat/gpui-rust-core` 合入 `dev` 并推送 `origin/dev`，清理临时特性分支；
2. 如需正式发版，严格遵循 `AGENTS.md` §4 标准双端混合发布流程：在 `dev` 更新 `VERSION.txt` / `windows/Version.h` / `windows/installer/MonitorSwitch.iss`，经用户确认后 `git merge --no-ff dev` 合入 `main`，在本机执行 `./scripts/release-macos-local.sh --push-tag --wait-windows`，发版完毕将 `dev` 对齐 `main` 并切回 `dev` 待命。
