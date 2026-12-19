# MiDisplay 多平台共享 Rust 核心（`core-rs`）架构与分阶段迁移执行规格书（`RUST_CORE_SPEC`）

- **文档状态**：已获用户正式验收批准（Approved · `core-rs` 跨平台内核演进与 Phase 0–6 多 Wave 并行编码唯一权威输入）
- **目标平台**：macOS 13.0+（`arm64 + x86_64`） · Windows 10 1809+ & 11（现网 `x64`，Phase 4 前新增 `arm64` 平台配置） · Linux（Wayland + PipeWire，X11 兜底） · HarmonyOS NEXT & OpenHarmony（`aarch64-unknown-linux-ohos` / `x86_64-unknown-linux-ohos`）
- **核心架构范式**：全联动能力收口 Rust 内核（Single Source of Truth）+ 平台原生薄壳（UI 与单机 I/O 胶水） · Sans-IO / Trait 反转 · $N \ge 2$ 无主从多节点 · 64-bit 能力协商 · 双通道 FFI（热路径无锁 Ring / 冷路径不可变 Snapshot + Intent） · 统一微秒时钟轴
- **设计语言与工程基线**：根目录 [`DESIGN.md`](../DESIGN.md)（iOS 26 Liquid Glass 单色极简体系）与 [`AGENTS.md`](../AGENTS.md)

> [!IMPORTANT]
> **五大工程红线（`core-rs` 全部 Phase 与全部 Worker 强制遵守）**
> 1. **`$0` 免费稳定签名与零付费内核驱动**：macOS 以静态库 `libmidisplay_core.a` 链入主可执行文件，**不新增任何 `.dylib` / `.framework` / XPC 子包**，因此 [`build.sh`](../build.sh) 的分层签名（先签 `Contents/Resources/adb`，再签主包；`subject.OU` 锚定 Designated Requirement，`codesign -dr -` 输出零 `cdhash`）与「设备控制和数据访问」TCC 授权跨版本免重授完全不受影响；Windows 继续复用 `LocalSystem + TokenUIAccess=1` 的 `MiDisplayInputService.exe`（[`windows/service/InputHelperRuntime.cpp`](../windows/service/InputHelperRuntime.cpp)）穿透 UAC / Winlogon，严禁自研内核驱动。
> 2. **纯 `swiftc` 无 Xcode 直编与 MSVC `/MD` 静态链接**：macOS 保持 `swiftc -target ${arch}-apple-macos13.0` + `lipo` 的 Universal 直编，仅新增 `-L build/rust-core -lmidisplay_core`（`lipo` 胖静态库）；Windows 的 `MonitorSwitch.vcxproj` 为 `/MD`（`MultiThreadedDLL`），Rust 目标 `*-pc-windows-msvc` **必须保持默认 `-crt-static` 关闭**（即 `/MD`），静态链接 `midisplay_core.lib` 并按 `cargo rustc -- --print native-static-libs` 追加系统导入库（如 `ntdll.lib; userenv.lib`），**零外部可疑 DLL**；严禁 `+crt-static`（会引入 `/MT` 与 `/MD` 混链的 `LNK2038`）。
> 3. **Windows 双进程托盘常驻私有工作集 `< 15 MiB`（目标 `<= 13.0 MiB`）与 Defender 零误报卫生**：以 [`windows/tests/TrayMemory.ps1`](../windows/tests/TrayMemory.ps1) 为硬门禁；严禁 `cmd.exe` / `powershell.exe` / `netsh.exe` / `schtasks.exe` / `sc.exe` 子进程，防火墙仅走 COM `INetFwPolicy2`（[`FirewallHelper.h`](../windows/FirewallHelper.h)）；因此主运行时拒绝 Tokio，采用 `mio` + 有界线程（空闲 Rust 堆 `<= 1.8 MiB`，见 2.3）。
> 4. **双通道 FFI 与 UI 重构彻底解耦**：热路径（音频 PCM、1000 Hz 键鼠）仅 `#[repr(C)]` 无锁 RingBuffer 零分配；冷路径仅「不可变 Snapshot（带 `generation`）+ Intent」；原生 UI 严格恪守 `DESIGN.md` 单色极简 Liquid Glass（禁用 `#0071E3` / `#007AFF` 与 Emoji），正在进行的 SwiftUI / WinUI 3 重构只需对接 Snapshot 与 Intent，与内核互不阻塞。
> 5. **四端 Pure Rust 零 OpenSSL / 零系统私有加密库**：密码学全部来自 RustCrypto / dalek 纯 Rust 实现；`cargo-deny` 将 `openssl` / `openssl-sys` / `native-tls` / `ring` / `aws-lc-sys` 列入永久禁用名单；全部 crate 须 100% 交叉编译通过 `aarch64-unknown-linux-ohos`。

---

## 1. 架构总纲与切分红线

### 1.1 现网双端重复建设痛点与演进驱动力

下表数据均取自当前 `dev` 分支的 `wc -l` 实测（含空行与注释），是后续全部迁移指标的唯一基线：

| 范围 | 文件数 | 行数 | 说明 |
|---|---:|---:|---|
| `macos/Sources/Core/` | — | 51,370 | 协议、状态机、KVM 仲裁、文件流、音频 DSP 等纯逻辑 + CoreAudio/CGEvent 胶水 |
| `macos/Sources/App/` | — | 45,019 | `@MainActor` 控制器与 SwiftUI/AppKit UI（含 5 个跨设备编排控制器 15,314 行） |
| **macOS 生产代码合计** | **93** | **96,389** | 另有 `macos/Tests/` 28,170 行，Swift 总计 124,559 行 |
| `windows/` C/C++（64 `.h` + 54 `.cpp`，含 `tests/` 20,985 + `tools/` 500） | 118 | 155,503 | 头文件即实现的 `PeerProtocol.h`（3,103）、`SoftKvmProtocol.h`（7,286）、`ClipboardSyncProtocol.h`（3,737）等 |
| `third_party/webrtc_aec3/{include,src}` | 2 | 871 | `midisplay_aec3.{h,cc}`，作为 `<ClCompile>` 直接编入 `MonitorSwitch.vcxproj`，macOS 经 `build/aec3` 静态库链入 |
| **Windows C/C++ 合计** | **120** | **156,374** | `155,503 + 871` |

**重复建设规模**：跨设备联网、线编解码、时钟同步、Symmetric KVM、文件流、显示端口同步与音频 DSP/路由/抖动缓冲，在 Swift 与 C++20 中以**两套手写镜像**存在，估算总量 **9.5 ~ 10.5 万行**（Windows 约 46,000 行纯协议/DSP/引擎头文件与源文件 + macOS `Core/{Peer,Synergy,Audio,PortHostSync,OffHostDisconnectPolicy}` 约 36,500 行 + 嵌在 macOS `@MainActor` 控制器内的约 15,300 行领域编排）。该重复带来四类可量化痛点：

1. **回归风险指数放大**：每个线协议字段（如 `0x35 KvmClockSync` 25 B、`MDA1` 32 B 头）须在 [`PeerProtocol.swift`](../macos/Sources/Core/Peer/PeerProtocol.swift)（3,602 行）与 [`PeerProtocol.h`](../windows/PeerProtocol.h)（3,103 行）各实现一次，靠人工对照与镜像单测维持一致；任何一端的位序、饱和或溢出处理偏差即造成跨端静默不兼容。
2. **多端音频回声无法在单端修复**：本机 CoreAudio/WASAPI 直出约 10 ms，而远端经 UDP + Jitter + PI-ASRC + 硬件/蓝牙约 30 ~ 250 ms，端到端延迟差由两端各自的播放路径决定；缺少一条**由唯一实现驱动的公共播放时间轴**，两份实现都无法保证 ±1 ms 对齐（详见第 5 章）。
3. **算法演进成本 ×2**：`SoftKvmStateMachine.swift`（6,204 行）与 `SoftKvmEngine.cpp`（9,468 行）、`FileStreamEngine.swift`（2,794 行）与 `ClipboardAndFileSync.cpp`（3,336 行）等每次需求变更都要双语重写 + 双套测试。
4. **四端扩展瓶颈**：Linux 与鸿蒙若沿用「再写一份」路线，重复代码将从 ×2 增至 ×4（≈ 20 万行以上）且无法共享 Golden Test Vectors；`core-rs` 将该成本降为「1 份内核 + N 份薄壳」。

### 1.2 「全联动 Rust 内核 vs 单机原生薄壳」全景分层架构

```mermaid
flowchart TB
    subgraph UI["原生 UI 层（保留，恪守 DESIGN.md 单色极简 Liquid Glass）"]
        UI_MAC["macOS · SwiftUI/AppKit 托盘/设置/HUD"]
        UI_WIN["Windows · WinUI 3 / Win32 托盘 + 隐藏 --ui 子进程"]
        UI_LNX["Linux · GTK4/Qt 托盘（Phase 4）"]
        UI_OHOS["鸿蒙 · ArkUI（Phase 4）"]
    end

    subgraph SHELL["单机 OS 胶水薄壳（保留，只做 I/O 回调与系统 API 适配）"]
        IO_AUD["音频 I/O 回调：CoreAudio · WASAPI · PipeWire · OHAudio"]
        IO_INP["输入钩子/注入：CGEventTap · InputService · libei/portal · 鸿蒙输入"]
        IO_SYS["DDC/CI · BLE/ADB · 软息屏 · 剪贴板/拖拽 OS 胶水 · Keychain/DPAPI"]
        IO_NET["网络系统钩子：qWAVE QoS/DSCP 回调 · Bonjour/分布式线索"]
    end

    subgraph FFI["midisplay-ffi-c：双通道 C ABI（catch_unwind 隔离）"]
        DP["Data Plane：无锁 repr(C) Ring（音频 PCM / 1000Hz HID）"]
        CP["Control Plane：不可变 Snapshot(generation) + Intent"]
    end

    subgraph CORE["core-rs 内核（Pure Rust · Sans-IO · 跨端唯一真相来源）"]
        RT["midisplay-runtime：actor/事件循环 · ArcSwap Snapshot · Intent · Phase 5 Agent 闸门"]
        M1["M1 midisplay-net + crypto：多节点互联 · 能力协商 · Noise/AEAD"]
        M2["M2 midisplay-clock：统一微秒时钟"]
        M7["M7 midisplay-audio：Sync Playout · 无锁混音 · AEC3"]
        M3M4["M3/M4 midisplay-display-sync：拓扑接缝 · DDC 中继 · 端口租约"]
        M56["M5/M6 midisplay-synergy：对等 KVM · 剪贴板 · 文件流"]
        PR["midisplay-proto：线协议 · 位图 · HostId"]
        P5["Phase 5 预留：ActorKind · CAP 32..35 · active_agent_session"]
    end

    UI --> CP
    SHELL --> DP
    SHELL -.-> CP
    DP --> RT
    CP --> RT
    RT --> M1 & M2 & M7 & M3M4 & M56
    M1 & M2 & M7 & M3M4 & M56 --> PR
    M56 -.-> P5
```

**职责切分矩阵**（`●` = 唯一实现所在；`○` = 仅 OS 胶水；`—` = 不涉及）：

| 模块 | 内核 `core-rs` | 薄壳保留的 OS 胶水（永不进内核） | UI |
|---|---|---|---|
| **M1** 多节点互联/能力协商/加密 | ● `mio`+`socket2` 套接字收发、会话、Noise、帧编解码、信任库逻辑、选路器、重连 | ○ 套接字 QoS 钩子（Windows qWAVE `apply_socket_qos`）、Keychain/DPAPI 私钥封装、Bonjour 线索 | 配对审批弹窗 |
| **M2** 统一时钟 | ● 选举、探针滤波、WLS/Kalman、`ClockSnapshot` | ○ `mach_continuous_time`/QPC/`CLOCK_MONOTONIC_RAW` 读数、`CGEvent`/LL Hook 时基桥 | — |
| **M3** 拓扑与接缝 | ● $N$ 节点物理 mm 坐标求解、接缝几何、辉光距离 | ○ `NSScreen`/`EnumDisplayMonitors`/`wl_output` 枚举、`CGWarp`/`SetCursorPos` | 布局画布、辉光 Overlay |
| **M4** 跨机显示协同 | ● DDC 中继状态机、`PortHostSync` 45 s 租约、`OffHostDisconnectPolicy` | ○ 本机 DDC/CI I/O（`DdcProtocol.h`）、红米 BLE/ADB（`BleProtocol.h`）、软息屏 | 端口主机卡片 |
| **M5** 对等 KVM | ● `PooledLedger`、`MotionLeaseArbiter`、按键合流、自适应回报率、`3×Esc` | ○ `CGEventTap`/`CGEventPost`、`WH_*_LL` + `InputService`、`libei`、光标隐藏 | 光标锁定提示 |
| **M6** 剪贴板与文件流 | ● 4 层防回环 FSM、多流引擎、BLAKE3、LZ4、续传、路径净化 | ○ `NSPasteboard`/OLE `IDataObject`/portal 剪贴板、文件句柄与虚拟文件、拖拽 OS 会话 | 传输胶囊 HUD |
| **M7** 同步音频 | ● $D_{\text{group}}$、延迟线、PI-ASRC、混音、AEC3 封装、PCM/Opus | ○ 采集/渲染 I/O 回调（仅推拉 Ring）、设备枚举与硬件延迟读数、虚拟麦桥 | 三栏折叠混音器 |
| **Phase 5** AI Agent 插槽 | ● 身份仲裁、CAP 位、审计、`active_agent_session` | ○ 截屏/UIA/AT-SPI 采集（未来） | 单色 Overlay |

### 1.3 面向四端演进的五大核心设计原则

1. **Pure Rust 零 OS 耦合与 I/O 反转（Sans-IO）**：内核 crate 不直接调用任何套接字、文件、线程、时钟或音频 API；一切外部世界经 `TransportIo`、`MonotonicClockSource`、`FileIo`、`AudioEndpoint` 等 Trait 注入。收益：同一份逻辑在 `midisplay-sim` 中以内存仿真网络 + 虚拟时钟 + 虚拟 DAC 做确定性单机多节点测试，生产环境则注入真实实现。
2. **$N \ge 2$ 无主从网状 / 自适应星型多节点模型**：现网在 `PeerLink`/`PeerLinkController` 中硬编码「一台本机 + 一台对端」（$N=2$）；`core-rs` 以 `NodeId` 集合建模，控制流 ≤ 8 节点全互联 Mesh，媒体/批量流按需点对点直连，时钟流为以参考节点为根的星型（第 4 章）。
3. **64-bit 细粒度能力协商与异构优雅降级**：每个节点广播 `CapabilityFlags: u64`（3.2），所有功能入口以「能力交集」决定启用、降级或隐藏，而不是 `if os == "windows"` 的硬编码分支。
4. **Workspace 领域内核与 FFI / UI 快照彻底解耦**：内核对外只暴露 `MdCoreSnapshotHeader` 递增 `generation` 的不可变快照与 `MdIntent` 命令；UI 层既不持有内核内部可变状态，也不被内核回调阻塞。
5. **统一微秒时钟轴驱动的异构延迟同步播放与因果事件全序**：同一条 $\hat{T}_{\text{unified}}$ 时间轴同时给出 M7 的 $T_{\text{play}}$ 与 M5 的 $\mathcal{K}(e)$ 仲裁键，消除「两个子系统各自校时」的口径分裂。

### 1.4 现网双端文件级精准对照与迁移处置映射总表

处置分类：`[替代删除]` 整文件由 `core-rs` 取代并删除；`[瘦身为薄 OS Adapter]` 保留 OS I/O 与 UI 胶水（给出**预估**保留行数，Phase 迁移完成后以 `wc -l` 复核）；`[完全不动]` 纯 OS 单机 I/O 或 UI，与 `core-rs` 无逻辑重叠。

#### 1.4.1 macOS（`macos/Sources/Core` 与 `macos/Sources/App`，共 35 个文件 51,795 行）

| 文件（`macos/Sources/`） | 当前行数 | 处置 | 预期保留 | 去向 / 保留内容 |
|---|---:|---|---:|---|
| `Core/Peer/PeerProtocol.swift` | 3,602 | `[替代删除]` | 0 | `midisplay-proto` |
| `Core/Peer/PeerConnection.swift` | 2,690 | `[瘦身为薄 OS Adapter]` | 260 | `midisplay-net`；保留 `NWConnection`/`NWListener` → `TransportIo` 适配 |
| `Core/Peer/PeerDiscovery.swift` | 1,449 | `[瘦身为薄 OS Adapter]` | 220 | `midisplay-net`；保留 Bonjour/`getifaddrs` 网卡枚举 |
| `Core/Peer/PeerCrypto.swift` | 378 | `[瘦身为薄 OS Adapter]` | 80 | `midisplay-crypto`；保留 Keychain 私钥落盘 |
| `Core/Peer/PeerClockSync.swift` | 260 | `[瘦身为薄 OS Adapter]` | 40 | `midisplay-clock`；保留 `mach_continuous_time` 时钟源 + CGEvent 时基桥 |
| `Core/Peer/DisplayWorkspaceStore.swift` | 408 | `[瘦身为薄 OS Adapter]` | 90 | `midisplay-display-sync`；保留 JSON 落盘 |
| `Core/Peer/LocalSeamWarpEngine.swift` | 943 | `[瘦身为薄 OS Adapter]` | 180 | `midisplay-display-sync`；保留 `CGWarpMouseCursorPosition` |
| `Core/Peer/PeerLinkDiagnostics.swift` | 616 | `[瘦身为薄 OS Adapter]` | 120 | `midisplay-runtime`；保留诊断面板文案 |
| `Core/LanScanner.swift` | 825 | `[瘦身为薄 OS Adapter]` | 150 | `midisplay-net`；保留 BSD `getifaddrs`/ARP 读取 |
| `Core/PortHostSync.swift` | 443 | `[替代删除]` | 0 | `midisplay-display-sync` |
| `Core/OffHostDisconnectPolicy.swift` | 582 | `[替代删除]` | 0 | `midisplay-display-sync` |
| `Core/Synergy/SoftKvmStateMachine.swift` | 6,204 | `[替代删除]` | 0 | `midisplay-synergy` |
| `Core/Synergy/FileStreamEngine.swift` | 2,794 | `[瘦身为薄 OS Adapter]` | 380 | `midisplay-synergy`；保留 `FileHandle` 读写 + 目录权限 |
| `Core/Synergy/TransferProgressModel.swift` | 1,285 | `[瘦身为薄 OS Adapter]` | 120 | `midisplay-runtime` Snapshot；保留 SwiftUI ViewModel 桥 |
| `Core/Synergy/SymmetricKvmArbitration.swift` | 858 | `[替代删除]` | 0 | `midisplay-synergy` |
| `Core/Synergy/SynergyWireModels.swift` | 584 | `[替代删除]` | 0 | `midisplay-proto` |
| `Core/Synergy/HidKeyMap.swift` | 558 | `[瘦身为薄 OS Adapter]` | 40 | `midisplay-synergy`；保留 `CGKeyCode` 直通表 |
| `Core/Synergy/ClipboardSyncEngine.swift` | 554 | `[替代删除]` | 0 | `midisplay-synergy` |
| `Core/Synergy/FileTreeWalker.swift` | 360 | `[替代删除]` | 0 | `midisplay-synergy`（`std::fs` 遍历） |
| `Core/Synergy/PasteTargetPolicy.swift` | 249 | `[瘦身为薄 OS Adapter]` | 150 | 保留 AX 前台窗口探测 |
| `Core/Synergy/SynergyPathSanitizer.swift` | 242 | `[替代删除]` | 0 | `midisplay-synergy` |
| `Core/Audio/SystemAudioOutputMonitor.swift` | 2,128 | `[瘦身为薄 OS Adapter]` | 700 | `midisplay-audio`；保留 CoreAudio 设备监听/延迟属性查询 |
| `Core/Audio/CoreAudioDirectedRenderer.swift` | 2,063 | `[瘦身为薄 OS Adapter]` | 520 | `midisplay-audio`；保留 AUHAL 回调 → `md_audio_render_mix_f32` |
| `Core/Audio/AudioUdpMediaEngine.swift` | 1,700 | `[替代删除]` | 0 | `midisplay-net` + `midisplay-audio` |
| `Core/Audio/AudioMixerModels.swift` | 1,457 | `[瘦身为薄 OS Adapter]` | 150 | `midisplay-runtime` Snapshot；保留 UI 模型桥 |
| `Core/Audio/CoreAudioProcessTapCapture.swift` | 711 | `[瘦身为薄 OS Adapter]` | 420 | 保留 ProcessTap IOProc → `md_audio_push_sys_capture_f32` |
| `Core/Audio/AudioHalLifecycleSupport.swift` | 702 | `[完全不动]` | 702 | 纯 CoreAudio HAL 生命周期，无跨端逻辑 |
| `Core/Audio/AcousticEchoCanceller.swift` | 655 | `[替代删除]` | 0 | `midisplay-audio::Aec3Processor` |
| `Core/Audio/AudioMediaWireCodec.swift` | 620 | `[替代删除]` | 0 | `midisplay-proto`（`MDA1`/`MDA2`） |
| `Core/Audio/AudioDspPipeline.swift` | 561 | `[替代删除]` | 0 | `midisplay-audio` |
| `App/PeerLinkController.swift` | 2,267 | `[瘦身为薄 OS Adapter]` | 420 | 保留 `@MainActor` Intent 派发 + Snapshot 绑定 |
| `App/ScreenCalibrationController.swift` | 1,552 | `[瘦身为薄 OS Adapter]` | 650 | 保留 `NSScreen` 校准覆盖窗口 |
| `App/SoftKvmController.swift` | 5,962 | `[瘦身为薄 OS Adapter]` | 1,100 | 保留 `CGEventTap`/`CGEventPost`/光标隐藏 |
| `App/ClipboardSyncController.swift` | 1,241 | `[瘦身为薄 OS Adapter]` | 380 | 保留 `NSPasteboard` changeCount 轮询 |
| `App/AudioMixerCoordinator.swift` | 4,292 | `[瘦身为薄 OS Adapter]` | 1,150 | 保留设备枚举 / TCC 权限 / 托盘绑定 |

#### 1.4.2 Windows（`windows/`，共 44 个文件 79,613 行）

| 文件（`windows/`） | 当前行数 | 处置 | 预期保留 | 去向 / 保留内容 |
|---|---:|---|---:|---|
| `PeerProtocol.h` | 3,103 | `[替代删除]` | 0 | `midisplay-proto` |
| `PeerLayout.h` | 2,635 | `[瘦身为薄 OS Adapter]` | 260 | `midisplay-display-sync`；保留 `EnumDisplayMonitors`/DPI |
| `PeerCrypto.h + PeerCrypto.cpp` | 1,209 | `[瘦身为薄 OS Adapter]` | 140 | `midisplay-crypto`；保留 CNG RNG + DPAPI 私钥 |
| `PeerLink.h + PeerLink.cpp` | 3,732 | `[瘦身为薄 OS Adapter]` | 520 | `midisplay-net`；保留 Winsock 重叠 IO → `TransportIo` |
| `LanScanner.h + LanScanner.cpp` | 1,528 | `[瘦身为薄 OS Adapter]` | 200 | 保留 `GetAdaptersAddresses` |
| `LocalSeamWarp.h` | 1,020 | `[瘦身为薄 OS Adapter]` | 220 | 保留 `SetCursorPos` |
| `FirewallHelper.h` | 431 | `[完全不动]` | 431 | COM `INetFwPolicy2` 规则（端口不变） |
| `SoftKvmProtocol.h` | 7,286 | `[替代删除]` | 0 | `midisplay-synergy` + `midisplay-proto` |
| `SoftKvmEngine.h + SoftKvmEngine.cpp` | 9,669 | `[瘦身为薄 OS Adapter]` | 1,300 | 保留 `WH_*_LL` 钩子/`InputServiceClient`/`SendInput` |
| `HidKeyMap.h` | 375 | `[瘦身为薄 OS Adapter]` | 60 | 保留 VK → 扫描码直通 |
| `ClipboardSyncProtocol.h` | 3,737 | `[替代删除]` | 0 | `midisplay-synergy` |
| `ClipboardAndFileSync.h + ClipboardAndFileSync.cpp` | 4,229 | `[瘦身为薄 OS Adapter]` | 1,500 | 保留 OLE `IDataObject`/虚拟文件/`CF_*` |
| `WinDragSessionMonitor.h + WinDragSessionMonitor.cpp` | 2,054 | `[完全不动]` | 2,054 | OLE 拖拽监视（OS 胶水，向 Core 报事件） |
| `CursorPortalOverlay.h + CursorPortalOverlay.cpp` | 1,947 | `[完全不动]` | 1,947 | UI 覆盖窗口 |
| `TransferCapsuleHud.h + TransferCapsuleHud.cpp` | 1,611 | `[完全不动]` | 1,611 | UI HUD |
| `PortHostSync.h` | 665 | `[替代删除]` | 0 | `midisplay-display-sync` |
| `OffHostDisconnect.h` | 915 | `[替代删除]` | 0 | `midisplay-display-sync` |
| `DdcProtocol.h` | 1,708 | `[完全不动]` | 1,708 | 本机 DDC/CI I/O（仅跨机中继走 Core） |
| `BleProtocol.h` | 2,078 | `[完全不动]` | 2,078 | 本机 BLE I/O |
| `ScreenIpBinding.h` | 546 | `[瘦身为薄 OS Adapter]` | 120 | `midisplay-display-sync`；保留 UI 绑定 |
| `ScreenCalibrationOverlay.h + ScreenCalibrationOverlay.cpp` | 3,348 | `[完全不动]` | 3,348 | UI 覆盖窗口 |
| `AudioDspPipeline.h` | 525 | `[替代删除]` | 0 | `midisplay-audio` |
| `AudioMixerProtocol.h` | 2,557 | `[替代删除]` | 0 | `midisplay-proto` + `midisplay-audio` |
| `AudioMixerEngine.h + AudioMixerEngine.cpp` | 8,828 | `[瘦身为薄 OS Adapter]` | 2,400 | 保留 WASAPI Process Loopback 采集/渲染线程 |
| `AudioOutputMonitor.h` | 363 | `[完全不动]` | 363 | WASAPI 设备监听 |
| `AudioMixerDeckControl.h + AudioMixerDeckControl.cpp` | 4,643 | `[完全不动]` | 4,643 | UI 控件 |
| `AudioRouterThumbnails.h` | 508 | `[完全不动]` | 508 | UI 缩略图 |
| `InputServiceProtocol.h` | 2,061 | `[完全不动]` | 2,061 | 托盘 ↔ InputService IPC 边界（保留） |
| `InputServiceClient.h + InputServiceClient.cpp` | 1,997 | `[完全不动]` | 1,997 | IPC 客户端 |
| `service/ServiceMain.cpp` | 1,562 | `[完全不动]` | 1,562 | `LocalSystem` 服务入口 |
| `service/InputHelperRuntime.h + InputHelperRuntime.cpp` | 2,743 | `[完全不动]` | 2,743 | `TokenUIAccess=1` 钩子/注入助手 |

#### 1.4.3 迁移前后双端代码消减净收益

| 指标 | macOS | Windows | 合计 |
|---|---:|---:|---:|
| 表内文件数 | 35 | 44 | 79 |
| 表内现网行数 | 51,795 | 79,613 | **131,408** |
| `[替代删除]` 行数 | 16,965 | 18,788 | 35,753 |
| `[瘦身为薄 OS Adapter]` 现网 → 预期保留 | 34,128 → 7,320 | 33,771 → 6,720 | 67,899 → 14,040 |
| `[完全不动]` 行数 | 702 | 27,054 | 27,756 |
| 迁移后保留总行数 | 8,022 | 33,774 | 41,796 |
| **净消减行数** | **43,773** | **45,839** | **89,612** |
| 消减占比 | 84.5% | 57.6% | 68.2% |

**对账与口径**：

- **净消减 89,612 行**与 1.1 的「9.5 ~ 10.5 万行重复建设」估算同量级；差额来自估算口径额外计入的测试镜像夹具（`macos/Tests/` 28,170 行与 `windows/tests/` 20,985 行中镜像协议/DSP 断言的部分），它们不在本表内，随各 Phase 迁为 `cargo test` + Golden Vectors（第 8 章）。
- **新增 Rust 生产代码预估约 57,000 行**（2.2 逐 crate 估算，不含 `midisplay-sim` 约 6,500 行与内联测试）；因此双语两份合计 89,612 行 → 一份约 57,000 行，**净减约 32,600 行**，且四端（含 Linux/鸿蒙）零增量复用。
- Windows 保留占比高（57.6% 消减）的原因：`DdcProtocol.h` / `BleProtocol.h` / `InputService*` / 全部 UI 覆盖窗口等 27,054 行是单机 I/O 或 UI，按红线 **不进内核**；这些文件在 Phase 3 之后只允许通过 C ABI 与内核交互，由评审门禁（第 8 章）拦截新增跨端逻辑。
- 第 6、7 章引用本表时，行数以 1.4.1 / 1.4.2 为准；若某文件在迁移中被拆分，必须同步更新本表。

---

## 2. Cargo Workspace 目录与 Crate 依赖拓扑

### 2.1 `core-rs/` 标准目录树

```text
core-rs/
├── Cargo.toml                       # workspace 根（见下）
├── rust-toolchain.toml              # channel = "1.81.0"; targets 见 CI 矩阵
├── deny.toml                        # cargo-deny：许可证白名单 + 禁用 openssl/ring/tokio 等
├── cbindgen.toml                    # 生成 midisplay_core.h（仅导出 md_* 符号）
├── .cargo/config.toml               # [target.*-ohos] linker = "$OHOS_NDK/.../aarch64-unknown-linux-ohos-clang"
└── crates/
    ├── midisplay-proto/             # 线协议 / 位图 / HostId / Golden Vectors（tests/golden/*.hex）
    ├── midisplay-crypto/            # Noise XX/IK、AEAD、HKDF、防重放窗口、信任库签名
    ├── midisplay-clock/             # M2 统一时钟（UnifiedClockEngine）
    ├── midisplay-net/               # M1 多节点传输运行时、选路器、重连、TransportIo
    ├── midisplay-audio/             # M7 同步播放 / 无锁混音 / AEC3 封装（含 build.rs 编译 midisplay_aec3.cc）
    ├── midisplay-display-sync/      # M3 拓扑接缝 + M4 DDC 中继 / PortHostSync / OffHostDisconnect
    ├── midisplay-synergy/           # M5 对等 KVM + M6 剪贴板与文件流
    ├── midisplay-runtime/           # actor 事件循环、Snapshot/Intent、Phase 5 Agent 闸门与审计
    ├── midisplay-ffi-c/             # staticlib：libmidisplay_core.a / midisplay_core.lib + midisplay_core.h
    ├── midisplay-sim/               # 离散事件多节点仿真（dev-only，不进发布产物）
    ├── midisplay-ffi-ohos/          # 【预留】ohos-rs NAPI 封装（Phase 4 启用，workspace `exclude`）
    └── midisplay-mcp/               # 【预留】MCP/JSON-RPC 桥接独立进程（Phase 5，workspace `exclude`）
```

`core-rs/Cargo.toml`（冻结基线）：

```toml
[workspace]
resolver = "2"
members = [
  "crates/midisplay-proto", "crates/midisplay-crypto", "crates/midisplay-clock",
  "crates/midisplay-net", "crates/midisplay-audio", "crates/midisplay-display-sync",
  "crates/midisplay-synergy", "crates/midisplay-runtime", "crates/midisplay-ffi-c",
  "crates/midisplay-sim",
]
# 预留 crate 在 Phase 0~4 不参与解析与编译（零构建成本）；Phase 4/5 启用时移入 members
exclude = ["crates/midisplay-ffi-ohos", "crates/midisplay-mcp"]

[workspace.package]
edition = "2021"
rust-version = "1.81"
publish = false

[workspace.lints.rust]
unsafe_code = "deny"                              # 各 crate 均声明 `[lints] workspace = true`，按 2.2 分级 forbid / 局部 allow

[workspace.lints.clippy]
undocumented_unsafe_blocks = "deny"

[profile.release]
opt-level = 3
lto = "thin"
codegen-units = 1
panic = "unwind"                                  # 必须 unwind：FFI 边界依赖 catch_unwind 防崩宿主
strip = "debuginfo"                               # 注：staticlib 本身不经最终链接器，DWARF/PDB 剥离同步由宿主 build.sh / link.exe 负责
```

同时，`core-rs/crates/midisplay-ffi-c/Cargo.toml` 必须显式指定库产物名为 `midisplay_core`（否则默认产出 `libmidisplay_ffi_c.a` 将导致双端链接器找不到文件）：

```toml
[package]
name = "midisplay-ffi-c"
version = "0.1.0"
edition.workspace = true
rust-version.workspace = true

[lints]
workspace = true

[lib]
name = "midisplay_core"                           # 强制产出 libmidisplay_core.a / midisplay_core.lib
crate-type = ["staticlib"]
```

> [!WARNING]
> `panic = "abort"` 会使 `catch_unwind` 失效并让任何内核 panic 直接击杀托盘进程，**严禁**为减小体积而改用；体积优化改走 `opt-level = "s"` 的 per-package override（仅限 `midisplay-synergy` 的非热路径模块），并以 Phase 0 的 `cargo bloat` 基线为准。

### 2.2 各 Crate 职责边界、公开 Trait 与 `unsafe` 安全分级

| Crate | 职责边界 | 关键公开 Trait / 类型 | `unsafe` 分级 | 生产代码预估 |
|---|---|---|---|---:|
| `midisplay-proto` | 全部线结构、操作码 `0x01..0x5F`、`CapabilityFlags: u64`、`PeerHostId` / `HostShortId` / `MonitorLeaseHostId`、`ActorId` + `ActorKind`、`MDP1` / `MDH2` / `MDH3` / `MDF3` / `MDA1` / `MDA2` 编解码、Golden Vector 单测；**零 I/O** | `WireCodec`（`encode_into` / `decode`）、`OpCode`、`NodeCapabilityDescriptor` | `#![forbid(unsafe_code)]` | 6,500 |
| `midisplay-crypto` | Noise `XX` / `IK`、AEAD 会话、`HKDF` 派生、512 包防重放窗口、`Ed25519` 信任签名、0-RTT Ticket | `AeadSession`、`NoiseInitiator` / `NoiseResponder`、`ReplayWindow512`、`TicketSealer` | `#![forbid(unsafe_code)]` | 2,800 |
| `midisplay-clock` | M2：`UnifiedClockEngine`、参考节点选举、Epoch 移交、最小 RTT 凸包 + WLS/Kalman、`ClockSnapshot` | `MonotonicClockSource`、`ClockReader`、`ClockEffect`（4.4） | `#![forbid(unsafe_code)]` | 2,600 |
| `midisplay-net` | M1：节点表、Mesh/Star 连接管理、四端口收发、3 级网卡选路器、重连与 Ticket 快恢、DRR 调度、Slab 帧池 | `TransportIo`、`NicSelector`、`FramePool`、`PeerSession` | `#![forbid(unsafe_code)]`（套接字 `unsafe` 全在 `socket2`/`mio` 内；DSCP 经壳层 `SocketQosHook` 回调） | 7,500 |
| `midisplay-audio` | M7：$D_{\text{group}}$、`LocalSyncDelayLine`、`PiAsrcV2`、无锁混音、$M \times N$ Lamport 路由、`Aec3Processor`、`PCM16LE`（Phase 1）及 `Opus 5ms CELT`（Phase 1.5 `bundled-opus`） | `PcmCodec`、`LatencyReport`、`MdSpscAudioRing`（`#[repr(C, align(64))]`） | **允许受审计局部 `unsafe`**：仅 `ring.rs`（SPSC `UnsafeCell`）、`aec3_ffi.rs` 与 Phase 1.5 `opus_ffi.rs`（随仓静态 C FFI）；其余模块 `forbid` | 11,000 |
| `midisplay-display-sync` | M3 `UnifiedWorkspaceLayout` 求解、接缝与 28 pt / 4 pt smoothstep 辉光、光学标尺校准（`0x14/0x15`）、M4 DDC 中继（`0x12/0x13`）、`PortHostSync`、`OffHostDisconnectPolicy` | `DdcExecutor`（壳层实现）、`PortLeaseBackend`、`SeamGeometry` | `#![forbid(unsafe_code)]` | 5,000 |
| `midisplay-synergy` | M5 `PooledLedger` / `MotionLeaseArbiter` / `UnifiedKeyMergeQueue` / `PerSourceKeyTracker` / 自适应回报率 / `3×Esc`；M6 剪贴板 FSM + 多流文件引擎 + 路径净化 | `InputSink`、`FileIo`、`ClipboardBackend`、`HidUsage` | `#![forbid(unsafe_code)]` | 14,500 |
| `midisplay-runtime` | 组合 M1–M7 的 actor 事件循环（≤ 3 后台线程 / 空闲 Rust 堆 `<= 1.8 MiB`）、`ArcSwap<CoreStateSnapshot>`、`CoreIntent` 分发、Phase 5 Agent 闸门与哈希链审计 | `ShellCallbacks`、`CoreStateSnapshot`、`CoreIntent` | `#![forbid(unsafe_code)]` | 4,500 |
| `midisplay-ffi-c` | `staticlib` + `cbindgen`；双通道 C ABI；`catch_unwind` 防火墙；`os_clock`（`mach_continuous_time` / QPC / `clock_gettime` 的 `MonotonicClockSource` 实现） | `md_*` C 符号（第 7 章） | **允许受审计 `unsafe`**：裸指针边界、OS 时钟 FFI；每个 `unsafe` 块带 `// SAFETY:` | 2,600 |
| `midisplay-sim` | 离散事件虚拟网络 / 虚拟 DAC / 虚拟时钟；丢包、乱序、`awdl0` 45 ms 尖峰、±100 ppm 漂移、180 ms 蓝牙偏差 | `SimNetwork`、`VirtualClock`、`SimNode` | `#![forbid(unsafe_code)]` | 6,500 |
| `midisplay-ffi-ohos` *(预留)* | `napi-ohos` 封装 `runtime` 供 ArkTS 调用；目标 `aarch64/x86_64-unknown-linux-ohos` | NAPI 导出表 | 局部 `unsafe`（NAPI 边界） | Phase 4 |
| `midisplay-mcp` *(预留)* | 独立进程 MCP / JSON-RPC 桥，经本机鉴权 IPC 连接 `runtime`：`list_hosts` / `capture_screen` / `query_ui_tree` / `inject_input` / `clipboard` / `transfer_file` | `McpTool` | `#![forbid(unsafe_code)]` | Phase 5 |

**生产代码预估合计 57,000 行**（不含 `midisplay-sim`；`6,500 + 2,800 + 2,600 + 7,500 + 11,000 + 5,000 + 14,500 + 4,500 + 2,600 = 57,000`），为 1.4.3 对账所用。

**关键 Trait 冻结签名（示意，后续章节细化不得破坏）**：

```rust
// midisplay-net：I/O 反转点（生产=mio+socket2；仿真=内存网络）
pub trait TransportIo: Send {
    fn nics(&self) -> Vec<NicInfo>;                                   // 含 tier、link_speed_mbps、is_wired
    fn tcp_listen(&mut self, port: u16) -> io::Result<ListenerId>;
    fn tcp_connect(&mut self, to: SocketAddr, via: NicId) -> io::Result<ConnId>;
    fn udp_bind(&mut self, port: u16, via: Option<NicId>) -> io::Result<UdpId>;
    fn send_tcp(&mut self, c: ConnId, frame: FrameRef<'_>) -> io::Result<usize>;
    fn send_udp(&mut self, u: UdpId, to: SocketAddr, dgram: &[u8], dscp: Dscp) -> io::Result<usize>;
    fn poll(&mut self, timeout: Duration, out: &mut Vec<IoEvent>) -> io::Result<()>;
}
// midisplay-synergy：OS 胶水回调（壳层经 C 函数表实现）
pub trait InputSink { fn inject(&mut self, batch: &[InjectEvent]) -> Result<(), InjectError>; }
```

### 2.3 关键三方依赖选型严审矩阵

准入四关：**(a)** 纯 Rust（或仅 `cc` 编译随仓 C 源）；**(b)** MIT / Apache-2.0 / BSD / CC0 许可证；**(c)** `x86_64-pc-windows-msvc`（`/MD`）、`aarch64-pc-windows-msvc`、`{aarch64,x86_64}-apple-darwin`、`{aarch64,x86_64}-unknown-linux-ohos` 全部可编；**(d)** 体积增量可控（下表为 release thin-LTO 估算，**以 Phase 0 `cargo bloat` 实测校准**）。

| 依赖（版本约束） | 用途 | 许可证 | 体积增量估算 | OHOS / MSVC `/MD` | 审核结论与特性开关 |
|---|---|---|---:|---|---|
| `serde` + `serde_json` `1` | `MDP1` / `MDH2` JSON 握手与信标、Snapshot JSON | MIT/Apache-2.0 | ~180 KiB | ✔ / ✔ | 通过；`default-features = false, features = ["derive", "std"]` |
| `x25519-dalek` `2` + `ed25519-dalek` `2` | Noise 静态/临时 DH、长期身份签名 | BSD-3-Clause | ~90 KiB | ✔ / ✔ | 通过；纯 Rust `curve25519-dalek`，**无汇编**，规避 `ring` 平台汇编坑 |
| `chacha20poly1305` `0.10` + `aes-gcm` `0.10` | `MDF3` / `MDA2` AEAD | MIT/Apache-2.0 | ~120 KiB | ✔ / ✔ | 通过；`aes` 经 `cpufeatures` **运行时**探测 AES-NI / ARMv8 Crypto，缺失则回落 ChaCha20-Poly1305 |
| `snow` `0.9` | Noise `XX` / `IK` 状态机 | Apache-2.0 OR MIT | ~70 KiB | ✔ / ✔ | 通过；**仅启用 `default-resolver`（RustCrypto 纯 Rust）**，关闭 `ring-resolver` / `hacl-star-resolver` |
| `sha2` + `hmac` + `hkdf` `0.12/0.13` | 指纹、Ticket、密钥派生 | MIT/Apache-2.0 | ~40 KiB | ✔ / ✔ | 通过；`sha2` 在 x86/ARM 自动用 SHA 指令（`cpufeatures`） |
| `blake3` `1` | 文件分块与整文件校验（M6），旧版 `SHA-256` 仅兼容校验 | CC0-1.0 OR Apache-2.0 | ~60 KiB | ✔ / ✔ | 通过；`cfg(target_env = "ohos")` 启用 `pure`（零 C/汇编），macOS/Windows 默认 SIMD 路径（`cc` 已在 AEC3 构建链内） |
| `lz4_flex` `0.11` | 自适应块压缩（M6） | MIT | ~35 KiB | ✔ / ✔ | 通过；`default-features = false, features = ["safe-encode", "safe-decode", "frame"]`，**全 safe**，无 `unsafe` 优化路径 |
| `socket2` `0.5` + `mio` `1` | 套接字选项（`IP_TOS` / `IPV6_TCLASS` / `TCP_NODELAY` / 绑定网卡）+ 事件循环 | MIT/Apache-2.0 / MIT | ~110 KiB | ✔ / ✔（Windows 用 AFD，需 `ntdll.lib`） | 通过；**主运行时选型的核心决策**，见下方「为何不用 Tokio」 |
| `arc-swap` `1` | Snapshot 无锁发布与读取 | MIT/Apache-2.0 | ~12 KiB | ✔ / ✔ | 通过 |
| `bitflags` `2` | `CapabilityFlags` 等位图 | MIT/Apache-2.0 | ~0 KiB（宏） | ✔ / ✔ | 通过 |
| `cc` `1`（build-dep） | Phase 1 按 `bundled-aec3` 编译随仓 `third_party/webrtc_aec3/src/midisplay_aec3.cc`；**Phase 1.5** 按 `bundled-opus` 编译随仓裁剪版静态 C `libopus`（5 ms CELT，Phase 1 零 Opus 依赖） | MIT/Apache-2.0（`libopus` 为 BSD-3-Clause） | 构建期（Phase 1.5 `bundled-opus` 静态体积约 `~110 KiB`） | ✔ / ✔ | 通过；MSVC 下传 `/MD`（对齐 `MonitorSwitch.vcxproj`），`midisplay_aec3.cc` 用 `/std:c++17 /EHs-c- /D_HAS_EXCEPTIONS=0 /GR-`，`libopus` 纯 C99 零外部依赖 |
| `p256` `0.13`（`ecdsa` 特性） | **仅迁移期**：验证现网 P-256 身份对 Ed25519 的交叉签名（3.1） | Apache-2.0 OR MIT | ~60 KiB | ✔ / ✔ | 通过；Phase 3 全网升级完成后经 Feature `legacy-p256` 整体移除 |
| `zeroize` + `getrandom` `0.2` | 密钥擦除、系统随机源 | MIT/Apache-2.0 | ~10 KiB | ✔ / ✔ | 通过；`getrandom` 走 `BCryptGenRandom`（Windows）/ `getentropy`（Apple）/ `getrandom(2)` syscall（Linux/OHOS） |

**为何主运行时选用 `mio` + 有界线程，而非 Tokio**：

1. **内存红线**：Windows 托盘常驻私有工作集 `< 15 MiB`（目标 `<= 13.0 MiB`）。Tokio 多线程运行时默认按核数起 worker 线程（每线程至少 1 MiB 保留栈 + 线程本地缓存）、独立 blocking pool（最多 512 线程）与 I/O driver，空闲驻留成本与 `rt-multi-thread` 的任务/定时器分片随核数线性增长；而本内核只有 ≤ 8 个对端、≤ 3 个后台线程，并发度是**确定且很小**的，异步运行时的调度器优势无从发挥。
2. **确定性与可仿真性**：`TransportIo` Trait + 单线程事件循环使 `midisplay-sim` 可 100% 确定性回放；Tokio 的工作窃取调度会引入不可重放的时序。
3. **依赖面**：`mio` 仅引入 `libc` / `windows-sys`；Tokio 全特性引入 `parking_lot`、`signal-hook-registry` 等数十个 crate，增大 Defender 启发式扫描面与 OHOS 适配风险。
4. **线程预算**：空闲时后台线程 `≤ 3`：`net-io`（`mio::Poll` + 定时轮）、`runtime-actor`（Intent 与状态机）、`bulk-worker`（仅文件传输期间按需拉起，空闲退出）；音频回调线程属壳层，不计入。

`deny.toml` 强制策略（节选；显式封禁外部动态/系统 `opus-sys` / `audiopus_sys` 绑定以防止引入外置 `opus.dll`/`libopus.dylib`，Phase 1 保持零 Opus 依赖，Phase 1.5 仅允许随仓静态 C `libopus` 经 `cc` 编译）：

```toml
[licenses]
allow = ["MIT", "Apache-2.0", "BSD-3-Clause", "BSD-2-Clause", "CC0-1.0", "Unicode-DFS-2016", "ISC"]
[bans]
deny = [{ name = "openssl" }, { name = "openssl-sys" }, { name = "native-tls" }, { name = "ring" },
        { name = "aws-lc-sys" }, { name = "aws-lc-rs" }, { name = "tokio" }, { name = "async-std" },
        { name = "audiopus_sys" }, { name = "opus-sys" }]
```

### 2.4 Crate 依赖方向有向无环图（DAG）与防循环编译期守卫

```mermaid
flowchart LR
    proto["midisplay-proto"]
    crypto["midisplay-crypto"]
    clock["midisplay-clock"]
    net["midisplay-net"]
    audio["midisplay-audio"]
    dsync["midisplay-display-sync"]
    syn["midisplay-synergy"]
    rt["midisplay-runtime"]
    ffic["midisplay-ffi-c"]
    sim["midisplay-sim (dev)"]
    ohos["midisplay-ffi-ohos (reserved)"]
    mcp["midisplay-mcp (reserved)"]

    clock --> proto
    net --> proto & crypto & clock
    audio --> proto & clock
    dsync --> proto & clock
    syn --> proto & clock
    rt --> net & audio & dsync & syn & clock & crypto & proto
    ffic --> rt & proto & clock
    ohos --> rt
    mcp --> proto
    sim -.-> rt & net & clock & audio
```

**分层规则（自上而下只允许向下依赖）**：L0 `proto`、`crypto`（互不依赖）→ L1 `clock` → L2 `net` / `audio` / `display-sync` / `synergy`（**同层互不依赖**，跨模块协作一律经 `runtime` 编排）→ L3 `runtime` → L4 `ffi-c` / `ffi-ohos`；`mcp` 仅依赖 `proto`（经 IPC 访问 `runtime`，不链接内核，保证不增加托盘内存与 Defender 面）；`sim` 仅作 `dev-dependency` 反向使用。

**防循环编译期守卫（三道）**：

1. **Cargo 本身**拒绝 crate 级循环依赖（`cyclic package dependency` 错误）。
2. **边集白名单测试** `midisplay-sim/tests/dag_guard.rs`：用 `cargo_metadata` 读取 workspace，断言实际边集 ⊆ 上图 `ALLOWED_EDGES`；新增边必须同步修改该常量与本节图，评审可见。
3. **层间禁令**：`audio` / `display-sync` / `synergy` / `net` 之间任何 `use midisplay_<peer>` 导致的同层边在上述测试中直接失败，防止 M5 与 M7 通过捷径耦合。

---

## 3. 多节点互联、能力协商与加密传输底座（M1）

### 3.1 $N \ge 2$ 多节点拓扑模型、双 `HostId` 体系与信任库升级

#### 3.1.1 双 `HostId` 体系（类型层面严格隔离）

| 标识 | 格式 | 生成与稳定性 | 唯一用途 | 现网位置 |
|---|---|---|---|---|
| `PeerHostId` | 36 字符小写 UUID v4 | 首次启动生成并持久化 | 对端身份、信任库主键、字典序比较（时钟选举 4.1）、`hostId` JSON 字段 | `PeerCrypto::GenerateUuidV4`；`PeerProtocol.swift` `hostId` |
| `HostShortId` | `u32`，`FNV-1a-32`（offset `0x811C9DC5`、prime `0x01000193`）对 36 个小写 ASCII 字节求哈希；结果为 `0` 则取 `1`（保证非零） | 由 `PeerHostId` 确定性派生 | `MDA1`/`MDA2` 头 `SourceHostShortId`、单端口多流解复用键、运行时索引 | [`AudioMixerModels.swift#L1448`](../macos/Sources/Core/Audio/AudioMixerModels.swift#L1448)、[`AudioMixerProtocol.h#L193`](../windows/AudioMixerProtocol.h#L193) |
| `MonitorLeaseHostId` | 本机：8 字符大写 Hex（`Config.hostId`）；对端合成：`PEER_` + 至多 11 位大写字母数字（不足 4 位补 `0`，无字母数字则 `PEER_LINK`，总长 `[9, 16]`） | 本机持久；对端值由 `PeerHostId` 确定性合成 | **仅**用于显示器端 BLE `PORT_HOST` / ADB `midisplay_port_hosts` 租约令牌，必须通过 `BleProtocol.isValidHostToken` | [`PeerProtocol.swift#L976-L998`](../macos/Sources/Core/Peer/PeerProtocol.swift#L976-L998)、[`PeerProtocol.h#L1791-L1814`](../windows/PeerProtocol.h#L1791-L1814) |

**铁律**：三者在 `midisplay-proto` 中为互不兼容的 newtype（`PeerHostId(Uuid36)` / `HostShortId(NonZeroU32)` / `MonitorLeaseHostId(LeaseToken)`），**不实现 `From<String>`**；唯一合法转换为 `PeerHostId::short()` 与 `PeerHostId::to_synthetic_lease_id()`（后者逐字节复刻上述现网合成算法并以 Golden Vector 锁定），杜绝「把租约令牌当作对端身份」的跨域误用。`HostShortId` 碰撞（$N \le 8$ 时概率约 $\binom{8}{2}/2^{32} \approx 6.5 \times 10^{-9}$）仅在 `v3 ↔ v3` 边的 `NodeCapabilityDescriptor` 交换时检测（`v2` 边保持无盐值原值以维持 100% 向下兼容），碰撞时 `PeerHostId` 字典序较大者以 `FNV-1a(uuid ‖ salt_byte)`（`salt_byte = 1, 2, …`）重算并广播。

#### 3.1.2 多节点拓扑

```mermaid
flowchart LR
    A["Node A (Reference Leader)"] <-->|"TCP 49528 控制 Mesh"| B["Node B"]
    A <-->|"TCP 49528"| C["Node C"]
    B <-->|"TCP 49528"| C
    A -.->|"TCP 49529 按需文件流"| B
    B -.->|"UDP 49530 单端口多流媒体直连"| C
    B -->|"MDC1 时钟探针（星型）"| A
    C -->|"MDC1 时钟探针（星型）"| A
```

- **控制面全互联 Mesh**：$N \le 8$ 时最多 $\binom{8}{2} = 28$ 条 TCP 控制连接，每节点至多 7 条；连接发起方确定性规则：`PeerHostId` 字典序较小者主动外呼，较大者被动监听；双方同时外呼产生的重复连接，由字典序较小者发起的那条胜出，另一条以专用关闭码 `DUP_CONN` 关闭（区别于 `0x03 peerUnpairNotify`，不触发解绑）。
- **数据面按需直连**：文件流（TCP `49529`）与实时媒体（**单端口 UDP `49530` 复用**）仅在有会话时点对点收发，空闲即停；每节点最多支持 16 条并发媒体接收流（在同一 UDP `49530` 套接字上按 `(SourceHostShortId, StreamKind)` 无锁解复用，经控制面 `0x45 audioStreamSubscription` 协商），**不新增任何防火墙端口**，100% 匹配现网 `windows/FirewallHelper.h:L26-L29`（`kAudioMediaUdpPort = 49530u`）。
- **发现**：沿用现网 UDP 49527 `MDP1` 广播 beacon + [`LanScanner`](../macos/Sources/Core/LanScanner.swift) 式子网探测；mDNS（macOS Bonjour / 鸿蒙分布式设备管理）仅作为**壳层可选线索**经 `PeerHint` 注入内核，不进入内核依赖。beacon 新增可选键 `"protoMax": 3, "capsHex": "0x..."`，仍 `≤ 512 B`（`PeerWireConstants.maxUdpPacketBytes`）。
- **与现网 $N=2$ 兼容**：全部既有 `0x01..0x46` 操作码语义不变；仅有一台对端时退化为单边，行为与现网逐字节一致。

#### 3.1.3 `TrustedPeerStore v3`：从无密钥明文信任到 Ed25519 指纹钉扎

现网 v2（`TrustedPeerRecord` 仅含 `peerHostId` / `peerHostName` / `peerOs` / `peerIdPubHex` / `pairedAtMs`，会话为**明文**帧，无线缆加密）升级为 v3：

```rust
pub struct TrustedPeerRecordV3 {
    pub peer_host_id: PeerHostId,
    pub ed25519_pub: [u8; 32],           // 长期身份公钥，TOFU 钉扎
    pub x25519_static: [u8; 32],         // Noise 静态公钥，由 Ed25519 签名绑定，可轮换
    pub legacy_p256_pub: Option<[u8; 65]>, // 迁移期保留（现网 x963 公钥）
    pub host_name: String, pub os: OsKind,
    pub paired_at_ms: i64, pub last_seen_ms: i64,
    pub min_proto_seen: u8,              // 降级防护（3.5）
    pub resume_secret_sealed: Option<Vec<u8>>, // 0-RTT Ticket 主密钥，经壳层 Keychain/DPAPI 封装
}
```

- **指纹**：`fp = SHA-256("MDv3-fp" ‖ ed25519_pub)[0..16]`，UI 以 8 组 4 位 Hex 展示（无 6 位配对码，延续现网零配对码体验）。
- **绑定签名**：Noise 握手载荷携带 `Ed25519.sign(sk_id, "MDv3-static" ‖ x25519_static ‖ peer_host_id)`，证明静态 DH 公钥归属该身份，使 Noise 静态密钥可轮换而不触发重新配对。
- **首次配对（Noise `XX`）**：被动方弹出审批（主机名 + OS + 指纹，**30 s** 超时自动拒绝）；批准后写入 v3 记录。
- **双向同时外呼自动互信（防同网段 MITM 增强）**：两端用户各自在 30 s 内向对方发起「配对」意图时，握手载荷携带 `pair_intent = 1`；若物理链路为 **Tier 0 有线直连（雷电/USB-C 桥接）** 则直接互相写入钉扎；若在共享局域网/Wi-Fi（Tier 1/2），双方 UI 同步展示相同的 4 组短指纹前缀（16-bit SAS），任一端用户单击一次「确认一致」即完成双向钉扎，既保持零输码体验又杜绝同网段 30 s 窗口冒名抢注。
- **TOFU 钉扎防篡改**：已配对身份的 `ed25519_pub` 一旦变化 → 硬失败 `E_PEER_KEY_CHANGED`，UI 红字警示并要求显式「重新信任」，**永不静默接受**。
- **平滑迁移（无需重新审批）**：已信任的 v2 对端首次完成 v3 握手时，对端在载荷中附带 `p256_cross_sig = ECDSA-P256(sk_p256, "MDv3-bind" ‖ ed25519_pub)`；本机用信任库中的 `peerIdPubHex`（P-256 x963）经 `p256` crate 验签，通过则就地升级为 v3 记录并保留 `legacy_p256_pub`；失败则按「未知身份」走 `XX` 审批。v2 文件保留只读副本 `*.v2.bak` 以支持回退到 Phase 0 之前的版本。

### 3.2 64-bit 能力协商协议（`CapabilityFlags` & `NodeCapabilityDescriptor`）

#### 3.2.1 `CapabilityFlags: u64`（`bitflags`，冻结）

| Bit | 常量 | 域 | 含义 |
|---:|---|---|---|
| `0` | `CAP_INPUT_CAPTURE` | M5 | 可捕获本机物理键鼠并抑制本机光标 |
| `1` | `CAP_INPUT_INJECT` | M5 | 可向本机注入合成 HID 键鼠事件 |
| `2` | `CAP_INPUT_ELEVATED_DESKTOP` | M5 | 可跨 UAC / Winlogon / 锁屏注入与捕获（`MiDisplayInputService`） |
| `3` | `CAP_SYS_AUDIO_CAPTURE` | M7 | 可捕获本机系统回环（ProcessTap / Process Loopback / PipeWire） |
| `4` | `CAP_SYS_AUDIO_LOCAL_MUTE` | M7 | 可在采集的同时静音本机直出（Sync Playout 本机延迟对齐的必要条件） |
| `5` | `CAP_AUDIO_DIRECTED_RENDER` | M7 | 可渲染到指定非默认端点并上报精确硬件延迟 |
| `6` | `CAP_MIC_CAPTURE_AEC` | M7 | 可采集麦克风并集成 AEC3 |
| `7` | `CAP_VIRTUAL_MIC_INJECT` | M7 | 具备可用虚拟麦桥（BlackHole / VB-Cable / PipeWire virtual source） |
| `8` | `CAP_AUDIO_CODEC_OPUS` | M7 (Phase 1.5) | 支持 48 kHz 5 ms 低延迟 CELT Opus（`PCM16LE` 为必选；Phase 1 恒发 `0`，Phase 1.5 启用 `bundled-opus` 后置 `1`） |
| `9` | `CAP_CLIPBOARD_TEXT_IMAGE` | M6 | 文本与 PNG 剪贴板同步 |
| `10` | `CAP_FILE_PULL_STREAM` | M6 | 索引式能力令牌拉取文件传输（`BLAKE3` + `LZ4`） |
| `11` | `CAP_CROSS_SCREEN_DRAG` | M6 | 四象限跨屏拖拽会话交接 |
| `12` | `CAP_DISPLAY_TOPOLOGY_MM` | M3 | 上报物理毫米显示边界 / EDID 并支持接缝光标跳转 |
| `13` | `CAP_DDC_CI_RELAY` | M4 | 可代远端执行本机 DDC/CI VCP（`0x60/0x62/0x8D`，`0x12/0x13`） |
| `14` | `CAP_SMART_MONITOR_LEASE` | M4 | 参与红米 BLE/ADB `PortHostSync` 与 `OffHostDisconnectPolicy` |
| `15` | `CAP_SYNC_PLAYOUT_V3` | M2/M7 | 支持统一时钟 PTS 的 `MDA2` 同步多设备播放 |
| `16` | `CAP_WINDOW_TELEPORT_RESERVED` | Phase 6 | *（保留）* 窗口跨端拖拽投送（Window Teleport，复用 `UDP 49530` `"MDV1"` 低延迟窗口帧流；Phase 0–5 恒发 `0`） |
| `17..31` | — | — | 保留（未来非 AI 能力），收到未知位**必须忽略**且原样回传，不得拒绝握手 |
| `32` | `CAP_SCREEN_CAPTURE` | Phase 5 | *（保留）* 按需截屏 / 低 FPS 帧 |
| `33` | `CAP_UI_TREE` | Phase 5 | *（保留）* Accessibility / UIA / AT-SPI / ArkUI 控件树 |
| `34` | `CAP_AGENT_CONTROL` | Phase 5 | *（保留）* 本机用户策略允许远端 `ActorKind::AiAgent` 操作（受 `AgentAuthLevel` 约束） |
| `35` | `CAP_VIRTUAL_DISPLAY` | Phase 5 | *（保留）* 可将 Agent 会话绑定到后台独立虚拟屏 |

Phase 0–4 期间所有平台对 Bit `16` 与 Bit `32..35` **恒发 `0`**（即使平台理论上具备能力），保证远期预留插槽零行为影响。

#### 3.2.2 `NodeCapabilityDescriptor`（`NCD1`，24 字节大端定长，Noise 载荷内交换）

| 字节偏移 | `[0]` | `[1]` | `[2]` | `[3]` | `[4]` | `[5]` | `[6]` | `[7]` | `[8..15]` | `[16..19]` | `[20]` | `[21]` | `[22..23]` |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 字段（大端） | `ver=1` | `os` | `form` | `clock_tier` | `boot_class` | `proto_min` | `proto_max` | `kvm_sym_ver` | `caps: u64` | `host_short_id: u32` | `audio_ep_cnt` | `hw_flags` | `reserved=0` |

`os`：`1 = macOS, 2 = Windows, 3 = Linux, 4 = OHOS`；`form`：`0 = Desktop, 1 = Laptop, 2 = Tablet, 3 = Phone, 4 = Headless`；`clock_tier` / `boot_class`：4.1 的选举排序键；`hw_flags` bit0 = `HW_AES`（AES-NI / ARMv8 Crypto 可用）、bit1 = `HW_WIRED_PRESENT`（存在 Tier 0/1 网卡）、bit2 = `ON_AC_POWER`。该描述符在 Noise `XX` 第 2/3 条消息载荷（`IK` 第 1/2 条）内**加密传输**，未认证前不暴露能力；beacon 中只含 `capsHex` 提示位。

#### 3.2.3 四端 × 细分形态默认能力矩阵

图例：`●` 默认具备；`○` 条件具备（需用户授权 / 附加组件 / 系统版本）；`×` 不具备。鸿蒙列依据 HarmonyOS NEXT 公开权限梯度推定，Phase 4 以真机校准。

| Bit | macOS 14.2+ | macOS 13.0–14.1 | Windows（含 InputService + VB-Cable） | Windows（无 InputService / 无 VB） | Linux Wayland（portal + libei + PipeWire） | Linux X11 | 鸿蒙 PC（2in1） | 鸿蒙平板 | 鸿蒙手机 |
|---|:-:|:-:|:-:|:-:|:-:|:-:|:-:|:-:|:-:|
| 0 输入捕获 | ● | ● | ● | ● | ○ | ● | ○ | × | × |
| 1 输入注入 | ● | ● | ● | ● | ○ | ● | ○ | × | × |
| 2 提权桌面 | × | × | ● | × | × | × | × | × | × |
| 3 系统音频采集 | ● | ○ | ● | ● | ● | ● | ○ | ○ | × |
| 4 本机静音 | ● | × | ● | ● | ○ | ○ | × | × | × |
| 5 定向渲染 | ● | ● | ● | ● | ● | ● | ○ | ○ | ○ |
| 6 麦克风 + AEC | ● | ● | ● | ● | ● | ● | ● | ● | ● |
| 7 虚拟麦 | ○ | ○ | ● | × | ● | ● | × | × | × |
| 8 Opus (Phase 1.5+) | ○ | ○ | ○ | ○ | ○ | ○ | ○ | ○ | ○ |
| 9 剪贴板 | ● | ● | ● | ● | ○ | ● | ● | ● | ● |
| 10 文件流 | ● | ● | ● | ● | ● | ● | ● | ○ | ○ |
| 11 跨屏拖拽 | ● | ● | ● | ● | ○ | ● | ○ | × | × |
| 12 物理拓扑 mm | ● | ● | ● | ● | ● | ● | ○ | ○ | × |
| 13 DDC 中继 | ● | ● | ● | ● | ○ | ○ | × | × | × |
| 14 显示器租约 | ● | ● | ● | ● | ○ | ○ | × | × | × |
| 15 同步播放 v3 | ● | ● | ● | ● | ● | ● | ● | ● | ● |
| 16 Phase 6 窗口投送 | 恒 `0` | 恒 `0` | 恒 `0` | 恒 `0` | 恒 `0` | 恒 `0` | 恒 `0` | 恒 `0` | 恒 `0` |
| 32..35 Phase 5 | 恒 `0` | 恒 `0` | 恒 `0` | 恒 `0` | 恒 `0` | 恒 `0` | 恒 `0` | 恒 `0` | 恒 `0` |

#### 3.2.4 优雅降级规则

| 编号 | 触发条件 | 降级行为 |
|---|---|---|
| R1 | 某节点 Bit3 = 1 且 Bit4 = 0（macOS 13–14.1、Windows 10 1809–1909 无 per-process loopback） | 该节点作为**音频源**时不参与同步组本机对齐：本机直出保持原生延迟，远端 sink 按 $D_{\text{group}}$ 对齐到**不含本机**的组，并在 Snapshot 标注 `sync_scope = RemoteOnly`（第 5 章） |
| R2 | Bit2 = 0 的 Windows（InputService 未安装/未运行） | 进入 UAC / 锁屏 / 高权窗口时 KVM 光标自动回收到本机并提示；不阻塞其余能力 |
| R3 | 对端缺 Bit15 | 该对端音频走 `MDA1` 非同步通道，不加入 Sync Playout 组，UI 显示「未同步」 |
| R4 | Linux Wayland 缺 portal `InputCapture` | Bit0 = 0：仅可作 KVM **被控端**（Bit1），不可作捕获源 |
| R5 | 鸿蒙手机 / 平板（Bit0/1 = 0） | 仅作 sink / 麦克风 / 剪贴板 / 文件节点；在拓扑中为被动瓦片 |
| R6 | 加密套件协商 | Noise 握手阶段**恒用** `Noise_{XX,IK}_25519_ChaChaPoly_SHA256`（避免加密载荷内才交换 `NCD1.hw_flags.HW_AES` 的先有鸡还是先有蛋死锁）；握手完成且双方 `NCD1.hw_flags.HW_AES` 均为 `1` 时，后续 `MDF3`/`MDA2` 数据帧以 `Split()` 导出的同一对 32 B 方向密钥切换为 AES-256-GCM（置 `MDF3.Flags.AES = 1`），否则全程保持 ChaCha20-Poly1305 |
| R7 | 任意能力位在运行期变化（拔出虚拟麦、InputService 重启） | 经 `0x39 CapabilityUpdate`（3.5.1）推送新 `NCD1`，对端按位掩码重算，不断连 |

**协商代数**：功能 $f$ 在有向对 $A \to B$ 上启用 $\iff \text{need}_{src}(f) \subseteq \text{caps}_A \ \wedge\ \text{need}_{dst}(f) \subseteq \text{caps}_B$。例如 KVM：$\{0\} \subseteq A \wedge \{1\} \subseteq B$；同步组：组内**全部** sink 满足 Bit15，否则缺位者被分流到 `MDA1` 通道（R3）。

### 3.3 传输层选型深度权衡与四端口体系

#### 3.3.1 四端口分离体系（冻结，与现网 `FirewallHelper.h` COM 规则 100% 兼容）

| 端口 | 协议 | 职责 | 套接字选项 | DSCP |
|---|---|---|---|---|
| `49527` | UDP | `MDP1` 发现 beacon + RTT 探针；v3 增 `MDC1` 时钟探针（4.3） | 广播/单播；探针与媒体同类标记以测得**同队列**延迟 | `EF (46)` |
| `49528` | TCP | 控制信令（心跳 `0x01/0x02`、拓扑、KVM `0x30..0x35`、混音 `0x40..0x46`） | `TCP_NODELAY`、`SO_KEEPALIVE` | `AF41 (34)` |
| `49529` | TCP | 大吞吐文件流，3 级 `P0 > P1 > P2` DRR 调度 | 4 MiB `SO_SNDBUF/RCVBUF`；拥塞控制沿用 OS（Windows CUBIC；Linux 可经 `TCP_CONGESTION` 选 BBR） | `P0 AF41` / `P1 CS0` / `P2 CS1` |
| `49530` | UDP | 单端口多协议实时数据面：按首 4B 魔数分流实时音频 `MDA1`/`MDA2`（再按 `SourceHostShortId` + `StreamKind` 解复用）、1000 Hz 鼠标微帧 `MDK1` 及远期 Phase 6 窗口投送流 `MDV1` | 单套接字复用；`SO_RCVBUF 1 MiB` | `EF (46)` |

`49529` 的 DRR 调度：`P0`（交互态：拖拽进行中、即时粘贴）> `P1`（前台用户传输）> `P2`（后台预取）；类间严格优先 + 低优先级最低保底带宽 5%（防饿死），类内多流 DRR（quantum：`P0` 256 KiB / `P1` 128 KiB / `P2` 64 KiB）。**Windows 的 DSCP**：`IP_TOS` 经 `setsockopt` 在现代 Windows 上被系统忽略，须经 qWAVE（`QOSAddSocketToFlow`，系统 DLL）；内核保持 `forbid(unsafe_code)`，由壳层经 `SocketQosHook(raw_socket, dscp)` 回调在套接字创建时施加。

#### 3.3.2 为何坚持「TCP + UDP 多通道」而非单端口 QUIC

| 维度 | 本方案（TCP 49528/49529 + UDP 49527/49530） | 单端口用户态 QUIC（如 `quinn`） |
|---|---|---|
| 防火墙兼容 | 4 个端口，沿用现网 COM `INetFwPolicy2` 规则，**升级零新增规则**；Windows Defender 卫生不变 | 新增 UDP 端口或复用现有端口，须改 `FirewallHelper.h` 并触发新一轮规则弹窗 |
| 密码学依赖 | RustCrypto 纯 Rust（`snow` + `chacha20poly1305`） | `rustls` 需 `ring` 或 `aws-lc-rs` provider——**均在 `deny.toml` 禁用名单**，违反红线 5 |
| 大文件吞吐 | OS 内核 TCP：TSO/LRO/RSC 卸载，单核通常可跑满 2.5GbE（≈ 295 MB/s 载荷）与雷电桥接；AEAD 开销见 3.4 | 用户态 UDP 需 GSO/GRO，Windows 需 USO（Win10 2004+）才接近，典型单核吞吐明显低于内核 TCP（公开基准量级 1–3 Gbps/核，非本项目实测）；且部分网卡/驱动对 UDP 限速 |
| 队头阻塞 | 控制/文件走独立 TCP 连接互不阻塞；音频/超低延迟走独立 UDP，**零队头阻塞** | 流间无 HOL，但 QUIC DATAGRAM 与流共享拥塞窗口，实时媒体受大文件拥塞反馈牵连 |
| 现网迁移 | v2 ↔ v3 同端口双栈滚动（3.5） | 须新增握手版本并整体切换，无法与旧客户端混布 |

结论：**保持并升级四端口体系**；QUIC 不进入 Phase 0–4，作为 ADR 备选（第 8 章风险表）。

#### 3.3.3 三级网卡选路器（`NicSelector`）

- **分级**：Tier 0 = 有线直连/雷电桥接（`169.254.0.0/16` 或 `fe80::/10` 链路本地，如 macOS `bridge0`、USB-C 网络）；Tier 1 = 有线 LAN；Tier 2 = Wi-Fi。**排除**：`awdl0`、`llw0`、`utun*`、虚拟机/容器网桥（探针 RTT 被 AWDL 信道跳变污染，亦不承载媒体）。
- **选路**：对每对节点的候选网卡并行发 `MDC1` 探针，取 `(tier, rtt_ewma)` 字典序最小者；**迟滞**：仅当候选 `rtt_ewma` 比现任低 `≥ 300 µs`，或候选 Tier 严格更低且稳定 `≥ 2 s`，才发起切换，避免抖动震荡。
- **无缝热升级（make-before-break）**：经新网卡以 Ticket 快恢建立新 TCP → 双方交换 `last_rx_seq` → 未确认帧以**原序号原密文**带 `FLAG_REPLAY` 重放（接收端按序号去重）→ 关闭旧连接；UDP 媒体仅切换目的地址，由 `MDA2` 的 `SeqNum` 连续性保持无感。

### 3.4 Noise `XX`/`IK` 端到端加密、`MDF3` AEAD 线帧、0-RTT 快恢与防重放

#### 3.4.1 握手与套件

- **固定握手套件**：首次配对恒用 `Noise_XX_25519_ChaChaPoly_SHA256`，已信任对端恒用 `Noise_IK_25519_ChaChaPoly_SHA256`（发起方已知响应方静态公钥；计入 TCP 三次握手 1 RTT + `MDH2` hello 1 RTT + Noise `IK` 1 RTT 共 3 RTT，或将 `IK` 首包附带于 `MDH2` 扩展字段压缩至 2 RTT）。握手期间纯软件 ChaCha20-Poly1305 开销 `< 30 µs`；握手完成后若双方加密交换的 `NCD1.hw_flags.HW_AES` 均为 `1`，数据面 `MDF3`/`MDA2` 自动切换为硬件加速 AES-256-GCM（16 B Tag，置 `MDF3.Flags.AES = 1`），否则保持 ChaCha20-Poly1305。
- **Prologue** = `SHA-256(client_hello_frame ‖ server_hello_frame)`（含完整 `MDH2` 帧），使明文握手 JSON 被篡改（如剥离 `vMax`）必然导致 Noise 失败，构成降级攻击的密码学防线（3.5）。
- **方向化媒体密钥派生（杜绝跨方向 Nonce 复用）**：握手完成后经 `snow::HandshakeState::dangerously_get_raw_split()` 取两个方向的 32 B TCP `MDF3` 密钥（**MDF3 不使用 Noise 传输消息分帧**，仅复用密钥与自定义单调 nonce）；同时对 UDP `MDA2` 媒体通道按方向独立派生 32 B AEAD 密钥：
  $$\text{media\_key}_{\text{dir}} = \text{HKDF-SHA256}\bigl(\text{handshake\_hash},\ \text{"md3 media "} \parallel \text{dir\_byte},\ 32\bigr)$$
  其中 `dir_byte = 0x01`（连接发起方 → 响应方）、`dir_byte = 0x02`（响应方 → 发起方），确保两个方向拥有密码学完全独立的密钥流。

#### 3.4.2 `MDF3` TCP AEAD 线帧（字节标尺，Big-Endian）

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+---------------------------------------------------------------+
|              Length = len(ciphertext) + 16 (u32)              |  [0..3]   ┐
+---------------+---------------+-------------------------------+           │ 12 B 头
|  MsgType (u8) |   Flags (u8)  |          StreamId (u16)       |  [4..7]   │ = AEAD AAD
+---------------+---------------+-------------------------------+           │
|                       SeqLow32 (u32)                          |  [8..11]  ┘
+---------------------------------------------------------------+
|                 Ciphertext (Length - 16 bytes)                |  [12..]
+---------------------------------------------------------------+
|            AEAD Tag, 16 bytes (Poly1305 / GHASH)              |  [last 16]
+---------------------------------------------------------------+
```

- 头部 12 B 与现网 `PeerFrameHeader` 逐字段同形（`payloadLen` 语义改为「密文 + Tag」长度，上限 `1,048,576 + 16`），整个头作为 AAD（头部篡改 → 解密失败）。
- `Flags`：bit0 `ENC`（握手后恒 1）、bit1 `AES`（所用套件提示）、bit2 `REPLAY`（迁移重放）、bit3 `EARLY`（0-RTT 早期数据）、bit4–7 保留必须为 0。
- **Nonce**（96 bit）= `0x00000000 ‖ counter_u64_BE`，`counter` 为该方向自 0 起**严格单调**的 64 位序号，`SeqLow32` 为其低 32 位；TCP 有序，接收端要求 `counter == expected`，否则 `E_SEQ_GAP` 关闭会话并走快恢。`counter ≥ 2^31` 或累计 `≥ 2^40` 字节前执行 HKDF 棘轮换钥（经控制帧 `0x38 SessionRekey` 通知，见 3.5.1 操作码表）。
- **零拷贝**：接收缓冲取自 `FramePool`（Slab）；`open_in_place` 就地解密，`FrameRef` 把同一块 Slab 直接交给消费者，全路径无额外 `memcpy`。池预算：控制池 `2 KiB × 64 / 对端`（≤ 0.9 MiB@7 对端，惰性增长），批量池 `262,172 B × 16 / 活跃传输`（精确容纳 `256 KiB` 最大分块 + `12 B` 头 + `16 B` Tag，见 §6.4.2），传输空闲 10 s 立即归还系统，保证空闲态 Rust 堆 `<= 1.8 MiB`。
- **AEAD 吞吐预算**：载荷带宽 $B$ 与单核 AEAD 吞吐 $\Theta$ 满足 CPU 占比 $\rho = B/\Theta$；2.5GbE（$B \approx 0.31$ GB/s）在 $\Theta \ge 1$ GB/s（AES-NI / ChaCha20 SIMD 的常见量级，**Phase 0 `criterion` 基线实测校准**）下 $\rho \le 31\%$；雷电桥接（$B$ 可达 $\sim 1$ GB/s）要求 `≥ 2` 条并发批量流分摊到多核，`bulk-worker` 按流数线程池化（≤ 4）。

#### 3.4.3 `MDA2` 40 字节 UDP 媒体帧（唯一权威字节标尺，Big-Endian）

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|      'M'      |      'D'      |      'A'      |      '2'      |  [0..3]   Magic = "MDA2" (4D 44 41 32)
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|Ver|D|E|Ch |Cdc|  StreamKind   |       FrameSamples (u16)      |  [4..7]   VerFlagsCodec | Kind | Samples
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                     SourceHostShortId (u32)                   |  [8..11]  32-bit FNV-1a HostShortId
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                          SeqNum (u32)                         |  [12..15] 每 (方向, StreamKind) 独立严格单调序号
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|               UnifiedCaptureTsUs 高 32 位 (i64 BE)            |  [16..19] M2 统一时钟采集时刻 (µs)
+---------------------------------------------------------------+
|               UnifiedCaptureTsUs 低 32 位                     |  [20..23]
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                   GroupPlayoutDelayUs (u32)                   |  [24..27] D_group(S_m) 预算 (µs, 0=Solo)
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|        SyncEpoch (u16)        |   SyncFlags   | ClkEpochLow8  |  [28..31] 音频同步代次 | 标志 | 时钟代次低8位
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                   AuthTag64 高 32 位 (AEAD Tag[0..4])         |  [32..35] 64-bit 截断 AEAD 认证标签
+---------------------------------------------------------------+
|                   AuthTag64 低 32 位 (AEAD Tag[4..8])         |  [36..39]
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|         Encrypted Payload (0B DTX / 960B PCM16LE / Opus)      |  [40..]   总长 <= 1000B (< 1280B MTU)
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

- **逐位语义契约（延续 `MDA1` 位域血统并扩展为 40 B）**：
  - `VerFlagsCodec`（`[4]`）：`Bits 7..6 = Ver`（`0b10 = 2`，与 `MDA1` 的 `0b01 = 1` 同一位偏移，旧解码器不会误判为 `Ver=0`）；`Bit 5 = D`（`1` = DTX 空载荷静音保活帧）；`Bit 4 = E`（v3 `MDA2` **恒为 `1`**，接收端收到 `E=0` 的 `MDA2` 必须直接丢弃）；`Bits 3..2 = Ch`（`0b01 = 1` 单声道、`0b10 = 2` 立体声）；`Bits 1..0 = Cdc`（`0 = PCM16LE`、`1 = Opus 5ms`）。
  - `StreamKind`（`[5]`）：`0x01 = HostSystemAudio`、`0x02 = GlobalActiveMic`。
  - `SyncEpoch`（`[28..29]`，`u16`）：音频同步组代次（每次 $D_{\text{group}}$ 阶跃或换钥递增）。
  - `SyncFlags`（`[30]`，`u8`）：`0x01 = SYNC_MODE_GROUP`（多端同步组生效）、`0x02 = SYNC_STEP_CROSSFADE`（通知接收端执行 80 ms 双指针等功率交叉淡化）、`0x04 = REDUNDANT_PREV`（Opus 5 ms CELT 帧附带上一帧冗余载荷用于单包丢包无损恢复）、`0x08 = CHIRP_CAL_PROBE`（声学自动校准导频）、`0x10 = SYNC_VALID`（`UnifiedCaptureTsUs` 已完成 M2 锁相校准）、`0x20 = EPOCH_MARKER`（时钟 Epoch 切换后首包）。
  - `ClkEpochLow8`（`[31]`，`u8`）：M2 `ClockSnapshot.epoch_id` 低 8 位。
- **AEAD 与唯一 Nonce 构造**：使用 `media_key_{dir}`（ChaCha20-Poly1305，或双方 `HW_AES=1` 时 AES-256-GCM），**AAD = `Header[0..31]`**（前 32 字节完整受认证保护），`AuthTag64 = Tag[0..8]`（前 8 B）；96-bit Nonce 构造为：
  $$\text{Nonce}_{96} = \text{SourceHostShortId}(4\text{ B}) \parallel \text{SyncEpoch}(2\text{ B}) \parallel \text{StreamKind}(1\text{ B}) \parallel \text{0x00}(1\text{ B}) \parallel \text{SeqNum}(4\text{ B})$$
  因方向由独立 `media_key_{dir}` 隔离，同向不同流由 `StreamKind` 隔离，同流由 `(SyncEpoch, SeqNum)` 严格单调递增，在数学上 **100% 根绝任何 `(key, nonce)` 复用**。依据 NIST SP 800-38D 对 64-bit 截断 GCM/AEAD 标签的安全界，单密钥调用上限锁定为 $2^{31}$ 包（200 pkt/s 下约 124 天），任一流 `SeqNum >= 2^31` 或 `SyncEpoch` 回绕前强制经 `0x38 SessionRekey` 派生新 `media_key_{dir}`。
- **尺寸**：`40 + 960 = 1000 B`，加 IPv6/UDP 头 48 B 共 1048 B `< 1280 B`（IPv6 最小 MTU），免分片。

#### 3.4.4 防重放与 Session Ticket 快速恢复（1-RTT 应用握手）

- **UDP 512 包滑动位图**（RFC 6479 风格，`ReplayWindow512 { top: u64, bits: [u64; 8] }`）：每个 `(SourceHostShortId, StreamKind)` 独立维护窗口；`check_and_set(seq)`——若 `seq > top`，整字左移 `min(seq - top, 512)` 位并清除腾出位，置 `top = seq` 与最低位后返回 `true`；否则取 `off = top - seq`，`off ≥ 512`（过旧）或对应位已置（重放）返回 `false`，否则置位返回 `true`。`MDA2` 的 32 位 `SeqNum` 与 `SyncEpoch` 联合扩展为 64 位 `(epoch_hi, seq32)` 后入窗；**先验 AEAD Tag 再更新窗口**，避免伪造包推进窗口。
- **Session Ticket 快速恢复（断线后 `< 150 ms`，含早期幂等帧）**：握手完成后响应方下发 `ticket = AEAD(ticket_key, {peer_host_id, resume_secret, expiry = now + 24 h, ticket_id})`；重连时发起方在 TCP 连接建立后（SYN/SYN-ACK 1 RTT）于同一应用层首飞行（flight）内发送 `MDH2 {"resume": ticket}` + 以 `early_key = HKDF(resume_secret, "md3 early", ticket_nonce)` 加密的 `EARLY` 帧，省去完整 `MDH2` + Noise 往返，**仅需 1 个应用层 RTT** 即完成双向会话密钥重派生。响应方保存 `ticket_id → 已见最大序号` 并**单次核销**；`EARLY` 帧仅允许幂等控制消息（心跳、状态同步），禁止注入类（`0x32`）与文件写类，防早期帧重放。恢复总耗时 $T_{\text{resume}} = 2 \cdot \text{RTT} + T_{\text{crypto}}$（TCP 建连 1 RTT + Ticket 恢复飞行 1 RTT）：有线 `RTT ≈ 0.3 ms`、Wi-Fi `p99 ≈ 40 ms` 均 `< 150 ms`；**断线检测**另计：网卡/RST 事件即时触发，静默黑洞由冻结常量 `HEARTBEAT_V3_MS = 500`（`500 ms` 心跳 × 2 次未应答 `≤ 1.0 s` 快速发起重连，满 6 次 `= 3.0 s` 触发 §4.1 时钟 Leader 重选；与 `v2` 旧对端相连时沿用现网 `2,000 ms` 心跳 / `2,500 ms` 超时）。Ticket 失效或身份变更则回落完整 `IK`/`XX`。

### 3.5 协议版本演进（`v2` ↔ `v3` 双栈滚动兼容）与 Golden Hex 测试向量

#### 3.5.1 `MDH2` JSON 扩展字段与双栈状态机

`client_hello` 在现网字段（`type, v, channel, hostId, hostName, os, clientTsMs`）基础上**仅追加**可选键：`"vMax": 3`、`"caps": "0x..."`、`"noisePub": "<base64 x25519>"`（及 `resume`）；`v` **继续为 `2`**，因此 v2 对端（Swift `Codable` 默认忽略未知键；Windows 解析器须由 Phase 1 前的 Golden 回归确认同样容忍）无感知地按 v2 应答（`"v": 2`，无 `vSelected`）。v3 响应方在 `server_hello` 增加 `"vSelected": 3`、`caps`、`noisePub`。

```mermaid
stateDiagram-v2
    [*] --> SendHello: 外呼 / 接入
    SendHello: 发送/接收 MDH2 hello（v=2 + vMax=3 + noisePub）
    SendHello --> LegacyV2: 对端应答无 vSelected
    SendHello --> NoiseXX: vSelected=3 且对端未知
    SendHello --> NoiseIK: vSelected=3 且已信任
    SendHello --> Resume0RTT: 持有有效 Ticket
    LegacyV2 --> Blocked: 本对 min_proto_seen=3
    LegacyV2 --> PlainV2: 允许降级（Phase 1–3 滚动期）
    Blocked --> [*]: E_DOWNGRADE_BLOCKED
    NoiseXX --> MDF3: 30s 审批通过（或双向互信）
    NoiseIK --> MDF3: 1-RTT
    Resume0RTT --> MDF3: 1-RTT
    Resume0RTT --> NoiseIK: Ticket 失效
    PlainV2 --> [*]: PeerPlaintextFrame 12B 头
    MDF3 --> [*]: AEAD 会话
```

| 对端组合 | 结果 | 说明 |
|---|---|---|
| v3 ↔ v3 | Noise + `MDF3` + 可选 `MDA2` | 全部 v3 特性 |
| v3 ↔ v2（Phase 1–3 滚动期） | 回落 v2 `PeerPlaintextFrame` + `MDA1` | 零中断；`NCD1` 缺失时本端按 `caps = 0x0` 视对端（仅 v2 既有功能） |
| v2 ↔ v2 | 现网行为不变 | — |
| 曾成功 v3 的对端突然只讲 v2 | `E_DOWNGRADE_BLOCKED` | `min_proto_seen = 3` 后默认拒绝降级，需用户显式「允许降级」开关 |

**v3 新增内核控制操作码**（落在 `0x01..0x5F` 总段内、避开现网 `0x01..0x2C`、KVM `0x30..0x35` 与混音 `0x40..0x46`）：

| 操作码 | 名称 | 方向 | 用途 |
|---|---|---|---|
| `0x36` | `ClockEpochAnnounce` | Leader → 全体 | 时钟 Epoch 切换与基准偏移广播（4.1） |
| `0x37` | `ClockEpochAck` | 全体 → Leader | Epoch 确认（携带本节点冻结的 $\Theta_i$ 摘要） |
| `0x38` | `SessionRekey` | 双向 | AEAD 棘轮换钥通知（3.4.2） |
| `0x39` | `CapabilityUpdate` | 双向 | 运行期 `NCD1` 变更推送（R7） |

#### 3.5.2 Golden Hex 测试向量（`midisplay-proto/tests/golden/m1_*.hex`，由独立 RFC 8439 实现交叉验证）

**向量 G1 — `HostShortId`（FNV-1a-32）**：`"3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58"` → `0x4679AD09`；`"a91c07d4-22be-4f6a-8d35-70e1b4c9f263"` → `0xEBE28462`。

**向量 G2 — 握手协商（`MDH2` 明文帧）**：

- `client_hello`（257 B JSON，帧头 `4d444832 00000101`，整帧 265 B，`SHA-256 = d25b55db…cedf`）：
  `{"type":"client_hello","v":2,"channel":"control","hostId":"3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58","hostName":"MacBook-Pro","os":"macos","clientTsMs":1766169667000,"vMax":3,"caps":"0x000000000000FFFF","noisePub":"AQIDBAUGBwgJCgsMDQ4PEBESExQVFhcYGRobHB0eHyA="}`
- `server_hello`（285 B JSON，帧头 `4d444832 0000011d`，整帧 293 B，`SHA-256 = 8a616b99…717b`）：
  `{"type":"server_hello","v":2,"ok":true,"vSelected":3,"hostId":"a91c07d4-22be-4f6a-8d35-70e1b4c9f263","hostName":"DESKTOP-WIN","os":"windows","clientTsEchoMs":1766169667000,"serverTsMs":1766169667004,"caps":"0x000000000000FFFF","noisePub":"QUJDREVGR0hJSktMTU5PUFFSU1RVVldYWVpbXF1eX2A="}`
- Noise Prologue = `SHA-256(client_hello_frame ‖ server_hello_frame)` = `88e5092b9a6cf82bf3b3cbae78bb819383db96f1bdfb25b27a2f3135fe9c3f71`。（`noisePub` 为测试占位字节 `01..20` / `41..60`，非真实密钥对。）

**向量 G3 — `MDF3` AEAD 封包**：套件 ChaCha20-Poly1305；方向密钥 `K = 00 01 02 … 1f`（32 B，测试用，等价 Noise `Split()` 输出）；`counter = seq`（注：会话首帧自 `seq = 0` 起，下表取会话中段连续帧 `seq = 1, 2`）。

| 项 | 帧 1（心跳 `0x01`，`seq = 1`） | 帧 2（`0x35` KvmClockSync Ping，`seq = 2`） |
|---|---|---|
| 明文 | `{"tsMs":1766169667000}`（22 B）=`7b2274734d73223a313736363136393636373030307d` | `00 ‖ t1(i64 BE = 9,000,000,000 = 0x0000000218711A00) ‖ t2=0 ‖ t3=0`（25 B） |
| AAD（12 B 头） | `00000026 01 01 0000 00000001` | `00000029 35 01 0000 00000002` |
| Nonce（12 B） | `00000000 0000000000000001` | `00000000 0000000000000002` |
| 密文 | `127e08aa7c799a401c46481982222e2426c60f70fecc` | `4dcab0f70865164ecd3eb8cdcdf0491827f31ace1184e9ed84` |
| Tag（16 B） | `1a1d3a5dcc42138173ce9a4808f82135` | `41e115e4d7466a995861bd77893fc8d7` |
| 整帧（hex） | `000000260101000000000001127e08aa7c799a401c46481982222e2426c60f70fecc1a1d3a5dcc42138173ce9a4808f82135`（50 B） | `0000002935010000000000024dcab0f70865164ecd3eb8cdcdf0491827f31ace1184e9ed8441e115e4d7466a995861bd77893fc8d7`（53 B） |

校验准则：`len` 字段 `0x26 = 22 + 16`、`0x29 = 25 + 16`；篡改头部任意 1 bit 或 Tag 任意 1 bit，`open_in_place` 必须返回 `AuthFail`。该实现已通过 RFC 8439 §2.8.2 官方向量自检。

**向量 G4 — `MDA2` 40 B 头 + 240 帧静音包（方向媒体密钥 `media_key_dir = 00 01 … 1f`，明文负载为 960 B 数字静音 `0x00`）**：

- 字段：`VerFlagsCodec = 0x98`（`Ver=0b10 [2], D=0, E=1, Ch=2 [Stereo], Cdc=0 [PCM16LE]`），`StreamKind = 0x01`（系统音频），`FrameSamples = 240 (0x00F0)`，`SourceHostShortId = 0x4679AD09`（G1），`SeqNum = 0x00001F40`，`UnifiedCaptureTsUs = 7,265,431,250 (0x00000001B10DAED2)`，`GroupPlayoutDelayUs = 85,000 (0x00014C08)`，`SyncEpoch = 3 (0x0003)`，`SyncFlags = 0x11`（`SYNC_VALID | SYNC_MODE_GROUP`），`ClkEpochLow8 = 0x01`。
- 头前 32 B（AAD）：`4d444132 98 01 00f0 4679ad09 00001f40 00000001b10daed2 00014c08 0003 11 01`
- Nonce（12 B）：`4679ad09 0003 01 00 00001f40`；`AuthTag64 = c432588159a9965d`；整帧 `40 + 960 = 1000 B`；密文前 16 B：`7dd526476a9d48f4a25366220c343a77`。

---

## 4. 统一微秒级多节点时钟同步引擎（M2）

### 4.1 参考时钟主节点（Reference Clock Leader）确定性选举与无跳变移交定理

**排序键**（字典序越小越优，泛化现网 $N=2$ `Mac-First` 规则）：

$$\text{Rank}(n) = \bigl(\text{os\_clock\_tier}(n),\ \text{boot\_stability\_class}(n),\ \text{host\_id\_lex}(n)\bigr)$$

| 分量 | 取值 | 依据 |
|---|---|---|
| `os_clock_tier` | macOS `0`（`mach_continuous_time`，24 MHz 硬件 tick）< Windows `1`（QPC）< Linux `2`（`CLOCK_MONOTONIC_RAW`）< OHOS `3` | 现网 `PeerClockSync.isLocalReferenceAxis`：异构配对固定 macOS 为基准 |
| `boot_stability_class` | `0` = 市电 + Tier 0/1 有线；`1` = 其余默认（**v2 旧节点缺省值**）；`2` = 电池 + 仅 Wi-Fi / 手机形态 | 减少休眠/断网导致的移交；位于 `os_clock_tier` 之后，故不改变现网 macOS 优先 |
| `host_id_lex` | 小写 `PeerHostId` 字典序，小者优 | 现网同构配对 `localId <= peerId` |

- **兼容性**：$N=2$ 且双方 `boot_stability_class` 相同（或一方为 v2）时，$\arg\min \text{Rank}$ 与现网 `isLocalReferenceAxis` 对所有输入**逐一等价**（Golden 夹具覆盖 `macos/windows` 四种异构/同构组合 × 大小写/空白 `hostId`）。v2 对端所在**边**按 v2 规则独立运行，不参与 $N \ge 3$ 统一 Epoch。
- **确定性选举**：$\ell^\star = \arg\min_{n \in \mathcal{L}} \text{Rank}(n)$（$\mathcal{L}$ 为存活集，**与到达顺序无关**，各节点本地可独立算出同一结果）。抗抖动迟滞：**失联** `3 s`（连续丢失 6 个 500 ms 心跳且探针无应答）才判 Leader 离线；**计划移交**（更优节点上线）要求该节点连续存活且 $\varepsilon \le 1\,\text{ms}$ 满 `30 s` 后才触发。
- **Epoch**：`epoch_id: u32` 单调递增；`ClockEpochAnnounce(0x36){epoch_id, leader_short_id, base_epoch_offset_us: i64}` 由新 Leader 广播，`0x37 ClockEpochAck` 回执。接收规则：`(epoch_id, -Rank)` 字典序更大者胜；**分区合并**时双方同号 Epoch 以 Rank 更优 Leader 为准，落败侧按下述定理做无跳变切换，其轴间累计偏差 $\delta$ 若 `≤ 20 ms` 则被限速吸收，否则置 `MARKER` 标志硬对齐一次并通知 M7 重新锁定 PI-ASRC、M5 清空租约窗口。

**统一时间轴形式化**。节点 $i$ 的本地单调钟读数记为 $\tau$（µs），$c_i(\tau)=\tau$。Epoch $e$ 的 Leader $\ell_e$ 定义统一时间 $T_{\ell_e}(\tau)=\tau+B_e$（$B_0=0$）；跟随者 $i$ 维护

$$\hat{T}_i(\tau)=\tau+\Theta_i(\tau),\qquad \dot{\Theta}_i(\tau)=\hat{\alpha}_i+\sigma_i(\tau),\quad |\hat{\alpha}_i|\le 250\,\text{ppm},\ \ |\sigma_i|\le s_{\max}=200\,\text{ppm}$$

其中 $\hat\alpha_i$ 为 4.3 估计的相对晶振斜率（补偿项），$\sigma_i$ 为朝目标偏移收敛的**限速校正项**（一阶收敛，时间常数 $t_c=2\,\text{s}$，$\sigma_i=\text{clip}\bigl((\Theta_i^\ast-\Theta_i)/t_c,\ \pm s_{\max}\bigr)$）。于是 $\Theta_i$ 绝对连续（Lipschitz 常数 $\le 450\,\text{ppm}$），且

$$\frac{d\hat{T}_i}{d\tau}=1+\dot\Theta_i\in[1-450\,\text{ppm},\ 1+450\,\text{ppm}]\ \Rightarrow\ \hat{T}_i\ \text{严格单调递增}.$$

> **定理 4.1（Epoch Handover Continuity Theorem）** 设 Epoch $e$ 的 Leader $\ell$ 离线，选举得新 Leader $m$，其在激活点冻结 $B_{e+1}:=\Theta_m^{(e)}(\tau_m^-)$ 并广播。则对每个存活节点 $i$（含 $m$），设其在本地时刻 $\tau_i$ 采纳 Epoch $e+1$，有
> $$\lim_{\tau\to\tau_i^-}\hat{T}_i(\tau)=\lim_{\tau\to\tau_i^+}\hat{T}_i(\tau),$$
> 即全网统一时间轴发生 **$0\,\mu\text{s}$ 阶跃跳变**，且 $\hat T_i$ 在切换前后保持严格单调。

*证明.* **(a) 新 Leader $m$**：新 Epoch 下 $\hat T_m^{(e+1)}(\tau)=\tau+B_{e+1}$。取 $B_{e+1}=\Theta_m^{(e)}(\tau_m^-)$，则 $\hat T_m^{(e+1)}(\tau_m^+)=\tau_m+\Theta_m^{(e)}(\tau_m^-)=\hat T_m^{(e)}(\tau_m^-)$（$c_m$ 连续），极限相等。
**(b) 跟随者 $i\ne m$**：采纳瞬间执行「**冻结播种**」$\Theta_i^{(e+1)}(\tau_i):=\Theta_i^{(e)}(\tau_i^-)$，目标 $\Theta_i^\ast:=\theta_{i\to m}+B_{e+1}$。链式偏移 $\theta_{i\to m}=\Theta_i^{(e)}-\Theta_m^{(e)}$（因 $\tau_i+\Theta_i^{(e)}=\tau_m+\Theta_m^{(e)}=T^{(e)}$ 同为旧统一时间），故 $\Theta_i^\ast=\Theta_i^{(e)}-\Theta_m^{(e)}+\Theta_m^{(e)}(\tau_m^-)\approx\Theta_i^{(e)}$：播种值与目标仅差残余估计误差，无需等待新探针。此后 $\Theta_i^{(e+1)}(\tau)=\Theta_i^{(e)}(\tau_i^-)+\int_{\tau_i}^{\tau}(\hat\alpha_i^{m}+\sigma_i(s))\,ds$，被积函数有界（$\le 450$ ppm），故 $\Theta_i^{(e+1)}$ 在 $\tau_i$ 处右连续且 $\Theta_i^{(e+1)}(\tau_i^+)=\Theta_i^{(e)}(\tau_i^-)$。
**(c) 合成**：$\hat T_i=\tau+\Theta_i$，$\tau$ 连续，故 $\hat T_i(\tau_i^+)=\hat T_i(\tau_i^-)$。
**(d) 单调**：由上式 $d\hat T_i/d\tau\ge 1-450\,\text{ppm}>0$ 在切换点两侧成立。
**(e) 斜率**：新旧 Leader 晶振差使 $\hat\alpha_i$ 一阶更新为 $\hat\alpha_i^{m}\approx\hat\alpha_i^{\ell}-\hat\alpha_m^{\ell}$（$|\cdot|\le 250$ ppm）；这是**斜率**（$C^1$）而非**取值**（$C^0$）变化，且被 (d) 的界所包络。$\blacksquare$

**推论**：(i) 任意两个跨越切换点的同源事件 $e_1,e_2$ 的统一时间戳保序，故 M5 仲裁键 $\mathcal{K}(e)$ 的全序不被打乱；(ii) M7 播放中的 PI-ASRC 仅需吸收 $\le 450\,\text{ppm}$ 的比率扰动（**向第 5 章提出的接口承诺**：`PiAsrcV2` 比率限幅须覆盖 $\pm 500$ ppm）；(iii) 切换后节点间偏差等于切换前偏差（$\Theta_i$ 未变），随后在 $\approx 3t_c = 6\,\text{s}$ 内收敛到直连探针精度。**Leader 失联到激活的空窗（≤ 3 s + 选举）**内各节点按最后 $\hat\alpha_i$ 自由外推（holdover），节点间偏差增长 $\le \Delta\alpha_{\text{res}}\cdot T_{\text{hold}}$；残余斜率不确定度 $\le 5$ ppm 时 $3\,\text{s}$ 仅累积 $\le 15\,\mu\text{s}$，holdover 上限 `10 s`，超限回落为 `uncertainty_us = 4000` 并标记 `HOLDOVER`。

### 4.2 四端高精度单调时钟源抽象与硬件时间戳桥接

| 平台 | 时钟源 | 换算（全整数，防溢出） | 硬件事件时间戳桥接 |
|---|---|---|---|
| macOS | `mach_continuous_time()`（含休眠） | $\mu s=\lfloor \text{ticks}\cdot\text{numer}/(\text{denom}\cdot 1000)\rfloor$，以 **128 位**中间量计算（现网 `multipliedFullWidth`/`dividingFullWidth`；Rust `u128`）；Apple Silicon `numer/denom = 125/3`（24 MHz） | `CGEvent.timestamp` 为 `mach_absolute_time` 纳秒基（不含休眠）：$t_{\text{ev}}=t_{\text{now}}-(\text{absNowNs}-\text{evNs})/1000$，钳位到 $[t_{\text{now}}-50\,000,\ t_{\text{now}}]$（现网 `maxCgEventBackdateUs`） |
| Windows | `QueryPerformanceCounter` | **商余拆分**：$\mu s=\lfloor t/f\rfloor\cdot 10^6+\lfloor (t \bmod f)\cdot 10^6/f\rfloor$，$(t\bmod f)\cdot10^6<f\cdot10^6$ 对 $f\le 9\times10^{12}$ Hz 不溢出 `i64`（现网 `PeerProtocol::MonotonicNowUs`） | `WH_KEYBOARD_LL`/`WH_MOUSE_LL`：入口读 QPC，扣除队列滞留 $\text{clamp}(\text{GetTickCount}-\text{hook.time},0,50)\,\text{ms}$，并对同源序列强制单调（`ComputeHookEventMonoUs`，`SoftKvmEngine.cpp#L67-L81`）；精度受 `GetTickCount` 粒度（典型 ≈ 15.6 ms）限制，KVM 定序的 $\varepsilon$ 窗必须不小于该量级 |
| Linux | `CLOCK_MONOTONIC_RAW`（不受 NTP 慢调；不含休眠） | $\mu s=\text{tv\_sec}\cdot10^6+\text{tv\_nsec}/1000$ | libei/evdev 事件时间基为 `CLOCK_MONOTONIC`：按批采样 $d=\text{RAW}-\text{MONOTONIC}$ 后平移 |
| OHOS | 优先 `CLOCK_MONOTONIC_RAW`，不可用回落 `CLOCK_BOOTTIME` | 同上 | 输入事件基准于 Phase 4 真机核实；按批采样 `now - event` 补偿 |

**休眠语义**：`counts_suspend()` 为 `false` 的源（Linux/OHOS RAW）与为 `true` 的源（macOS/Windows）在睡眠唤醒后相位不同；任何节点收到 `on_resume()` 必须**清空探针窗口并以新成员重入**（其 $\Theta$ 失效），由选举/迟滞逻辑重新并入当前 Epoch，绝不沿用睡前偏移。

### 4.3 `0x35 v3` 内联微秒探针、32 样本最小 RTT 凸包滤波与 WLS/Kalman 联合估计

**探针通路**：v3 在 UDP `49527` 新增 `MDC1` 帧（`"MDC1"(4B) ‖ body(25B) ‖ Tag64(8B)` = 37 B；body 与现网 `PeerKvmClockSyncPacket` 逐字节相同：`kind(1) ‖ t1(i64 BE) ‖ t2 ‖ t3`；`Tag64 = HMAC-SHA256(k_clock, "MDC1" ‖ body ‖ src_short ‖ dst_short)[0..8]`，`k_clock = HKDF-SHA256(handshake_hash, "md3 clock", 32)`），以绕开 TCP Nagle/重传对 RTT 的污染；TCP `0x35` 保持字节不变作回退（经 `MDF3` 后 53 B，见 G3）。**时间戳纪律**：响应方在 `net-io` 线程的 `recv` 返回后**第一条语句**取 $t_2$、`send` 前**最后一条语句**取 $t_3$，全程零排队、零分配、零 actor 跳转，要求 $t_3-t_2<20\,\mu\text{s}$（p99；含 2 次 8 B HMAC 约数 µs），不达标样本（$t_3-t_2>5\,\text{ms}$）丢弃。

**单样本**：$\rho_k=(t_4-t_1)-(t_3-t_2)$，$\hat\theta_k=\lfloor((t_2-t_1)+(t_3-t_4))/2\rfloor$（$\theta$ = 对端钟减本地钟）。

> **引理 4.3.1（单样本误差界）** 令前/后向单向时延为 $d_f,d_b\ge 0$，则 $\hat\theta_k-\theta=(d_f-d_b)/2$，而 $\rho_k=d_f+d_b$，故 $|\hat\theta_k-\theta|\le\rho_k/2$。*证.* 由 $|d_f-d_b|\le d_f+d_b$。$\blacksquare$

**(1) 样本门控与尖峰剔除**：沿用现网门限 $0\le\rho\le 200\,\text{ms}$（空窗口放宽 $500\,\text{ms}$）；设窗口 $W=32$ 样本环形缓冲 $\{(\tau_k,\hat\theta_k,\rho_k)\}$（$\tau_k=t_4$，较现网 16 槽扩容一倍，内存 $32\times24\,\text{B}$），$\rho_{\min}=\min_k\rho_k$，仅保留
$$Q=\{k:\ \rho_k\le\max(2\rho_{\min},\ \rho_{\min}+1000\,\mu\text{s})\}$$
即以 $\rho_{\min}=2\,\text{ms}$ 的 Wi-Fi 为例，`awdl0` 周期性 $45\,\text{ms}$ 非对称尖峰（$\rho>4\,\text{ms}$）被整体剔除；同时 `NicSelector` 禁止在 `awdl0`/`llw0` 上发探针（3.3.3）。

**(2) 最小 RTT 凸包与确定性不确定度**：线性漂移模型 $\theta(\tau)=\theta_0+\alpha(\tau-\tau_{\text{ref}})$，$|\alpha|\le250$ ppm。由引理 4.3.1，每个 $k\in Q$ 给出可行条带 $|\theta_0+\alpha(\tau_k-\tau_{\text{ref}})-\hat\theta_k|\le\rho_k/2$；可行域 $\mathcal F\subset\mathbb R^2$ 是 $\le 2|Q|+2$ 条半平面之交，其 $\theta$ 方向的上下包络由点集 $\{(\tau_k,\hat\theta_k\pm\rho_k/2)\}$ 的**上/下凸包**以 $O(W\log W)$ 求得（Moon–Skelly–Towsley 型凸包算法）。记当前时刻可行区间 $[\theta_{lo},\theta_{hi}]$，半宽 $h=(\theta_{hi}-\theta_{lo})/2\ \le\ \rho_{\min}/2$。若 $\mathcal F=\emptyset$（钟阶跃或路径突变）→ 上报 `ClockDiscontinuity`，保留最近 4 样本重启。残差不确定度上界
$$\varepsilon_i=\text{clamp}\bigl(h+\varepsilon_{\text{chain}},\ 250,\ 4000\bigr)\ \mu\text{s}$$
$\varepsilon_{\text{chain}}$ 对直连 Leader 为 $0$，经一跳中继（Leader 不可直达的部分 Mesh）累加上游 $\varepsilon$。该式在 $\rho_{\min}\to$ 单样本时退化为现网 $\varepsilon=\text{clamp}(\lfloor\rho_{\min}/2\rfloor,250,4000)$。**物理极限**：路径不对称（Wi-Fi 上下行不等）在时间域不可观测，$\varepsilon$ 是保证界而非典型误差；M7 的 ±1 ms 目标在有线/低抖动 Wi-Fi 上以 $\varepsilon\le1000\,\mu$s 判定「紧同步」，否则标记 `BestEffort` 并依赖手动声学偏移（第 5 章）。

**(3) WLS 冷启动**：权重 $w_k=1/(\rho_k^2/12+1)$（均匀误差方差 + 1 µs 量化），$\bar\tau=\sum w\tau/\sum w$，$\bar\theta=\sum w\hat\theta/\sum w$：
$$\hat\alpha=\frac{\sum w_k(\tau_k-\bar\tau)(\hat\theta_k-\bar\theta)}{\sum w_k(\tau_k-\bar\tau)^2},\qquad \hat\theta_0=\bar\theta-\hat\alpha(\bar\tau-\tau_{\text{ref}})$$
样本数 $<8$ 或时间跨度 $<2\,\text{s}$ 时令 $\hat\alpha=0$（杠杆臂不足）；$\hat\alpha$ 钳位 $[-250,250]$ ppm。

**(4) Kalman 稳态**：状态 $x=[\theta\ (\mu s),\ \alpha\ (\text{ppm}=\mu s/s)]^\top$，步长 $\Delta$（秒）：

$$F=\begin{bmatrix}1&\Delta\\0&1\end{bmatrix},\quad Q=\begin{bmatrix}q_\theta\Delta+q_\alpha\Delta^3/3 & q_\alpha\Delta^2/2\\ q_\alpha\Delta^2/2 & q_\alpha\Delta\end{bmatrix},\quad H=[1\ \ 0],\quad R_k=\rho_k^2/12+1$$

预测 $x^-=Fx,\ P^-=FPF^\top+Q$；新息 $y=\hat\theta_k-Hx^-$，$S=HP^-H^\top+R_k$，$K=P^-H^\top/S$；更新 $x=x^-+Ky$，$P=(I-KH)P^-(I-KH)^\top+KR_kK^\top$（Joseph 形式，保正定）。常数：$q_\theta=0.25\,\mu s^2/s$，$q_\alpha=4\times10^{-4}\,\text{ppm}^2/s$，$P_0=\text{diag}(\rho_0^2/4,\ 250^2/3)$。**门控**：$y^2>9S$ 拒收，连续 4 次拒收则以 WLS 重新播种；每次更新后将 $\hat\theta(\tau_{\text{now}})$ **投影**入凸包区间 $[\theta_{lo},\theta_{hi}]$，使点估计恒落在保证区域内；$\hat\alpha$ 钳位 $[-250,250]$ ppm 后写出 `skew_ppb = round(1000·α̂)`。

**调度**：连接建立后 8 个探针 @ 50 ms 快速播种；之后 2 Hz 至窗口填满（≈ 16 s）；稳态 1 Hz；$\hat\alpha$ 标准差 $<0.5$ ppm 且 $\varepsilon$ 稳定 60 s 后降至 0.2 Hz。Leader 对 $N-1$ 个跟随者各 ≤ 2 Hz 的 37 B 探针，$N=8$ 时应用层载荷 `< 1 KiB/s`（计入 IP/UDP 头 `< 2 KiB/s`）。

**数值例**：$t_1=10{,}000{,}000,\ t_2=13{,}000{,}900,\ t_3=13{,}000{,}920,\ t_4=10{,}001{,}940$ → $\rho=1{,}920$，$\hat\theta=2{,}999{,}940$（真值 $3{,}000{,}000$，偏差 $-60\le\rho/2=960$ ✓），$\varepsilon=\text{clamp}(960,250,4000)=960\,\mu\text{s}$。

### 4.4 `midisplay-clock` 冻结 Rust 接口契约

同一份 `ClockSnapshot` 同时驱动 **M5 KVM 因果仲裁**（把事件 `local_mono_us` 映射为 $\tilde t_{\text{unified}}$，写入 $\mathcal K(e)$）与 **M7 ±1 ms 同步播放**（把 $T_{\text{play}}$ 映射回本地 DAC 时刻）：

```rust
/// 统一时间戳（µs，Leader 轴）；newtype 防止与本地单调 µs 混用。
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub struct UnifiedTimestampUs(pub i64);

/// POD 快照：40 B、align 8；单写者（runtime actor）发布，音频 RT 线程经 `ClockReader` 无锁读取。
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ClockSnapshot {
    pub epoch_id: u32,
    pub leader_short_id: u32,           // HostShortId
    pub flags: u32,                     // SYNCHRONIZED=1<<0 IS_LEADER=1<<1 HOLDOVER=1<<2 SLEWING=1<<3 EPOCH_PENDING=1<<4
    pub uncertainty_us: u32,            // ε_i，clamp [250, 4000]
    pub local_ref_us: i64,              // τ_ref
    pub unified_ref_us: i64,            // T̂(τ_ref)
    pub skew_ppb: i32,                  // α̂ × 1000；|skew_ppb| ≤ 250_000
    pub generation: u32,                // 每次发布 +1（seqlock）
}
impl ClockSnapshot {
    /// T̂(τ) = U_ref + Δ + round(Δ·skew_ppb / 1e9)，Δ = τ − τ_ref；中间量 i128。
    pub const fn local_to_unified_us(&self, local_us: i64) -> UnifiedTimestampUs;
    /// 逆映射 Δ = round((U − U_ref)·1e9 / (1e9 + skew_ppb))；往返误差 ≤ 1 µs。
    pub const fn unified_to_local_us(&self, u: UnifiedTimestampUs) -> i64;
    pub fn skew_ppm(&self) -> f64 { self.skew_ppb as f64 / 1000.0 }
    pub const fn uncertainty_us(&self) -> u32 { self.uncertainty_us }
}

/// 本地单调时钟源（Sans-IO 注入点：生产由 midisplay-ffi-c::os_clock 实现，仿真为 VirtualClock）。
pub trait MonotonicClockSource: Send + Sync + 'static {
    fn now_us(&self) -> i64;                       // 严格不回退
    fn source_id(&self) -> ClockSourceId;          // MachContinuous / Qpc / MonotonicRaw / BootTime / Virtual
    fn resolution_ns(&self) -> u32;
    fn counts_suspend(&self) -> bool;
    fn hw_event_to_mono_us(&self, hw: HwEventTimestamp /* MachAbsoluteNs|QpcTicks|HookTickMs32|MonotonicNs */, now_us: i64) -> i64;
}

pub enum ClockEffect {   // Sans-IO 输出：由 net/runtime 执行
    SendProbe { peer: HostShortId, path: ProbePath /* UdpMdc1 | TcpKvm0x35 */, ping: ClockProbe },
    BroadcastEpoch(EpochAnnounce), SendEpochAck { to: HostShortId },   // 0x36 / 0x37
    ArmTimer { at_us: i64 }, Status(ClockStatus /* Synchronized | Holdover | Discontinuity */),
}

pub struct UnifiedClockEngine { /* 私有：窗口、Kalman、Epoch 状态机、Peer 表 */ }
impl UnifiedClockEngine {
    pub fn new(cfg: ClockConfig, clock: Arc<dyn MonotonicClockSource>, me: NodeClockDescriptor) -> (Self, ClockReader);
    pub fn on_membership(&mut self, now_us: i64, live: &[NodeClockDescriptor]);   // 触发选举/迟滞
    pub fn on_probe_reply(&mut self, from: HostShortId, s: ProbeSample);          // t1..t4
    pub fn on_probe_request(&self, ping: &ClockProbe, t2_us: i64) -> ClockProbe;  // 内联响应，零分配
    pub fn on_epoch_announce(&mut self, now_us: i64, a: EpochAnnounce);
    pub fn on_resume(&mut self, now_us: i64);                                     // 休眠唤醒：清窗并重入
    pub fn poll(&mut self, now_us: i64, out: &mut Vec<ClockEffect>);
    // ---- 消费者面（与 ClockReader 同语义）----
    pub fn snapshot(&self) -> ClockSnapshot;
    pub fn local_to_unified_us(&self, local_us: i64) -> UnifiedTimestampUs;
    pub fn unified_to_local_us(&self, u: UnifiedTimestampUs) -> i64;
    pub fn skew_ppm(&self) -> f64;
    pub fn uncertainty_us(&self) -> u32;
    /// 输出对指定对端的 RTT / 抖动滑窗统计，供 M7 计算保守单向传输延迟上界（`rtt_p99_us / 2 + uncertainty_us`）。
    pub fn path_stats(&self, peer: HostShortId) -> Option<PathStats /* rtt_min_us, rtt_p99_us, jitter_rfc3550_us */>;
    /// 对端未校准原生 monoUs（v2 `senderClockSynced == false`）→ 统一轴（对应现网 `peerToUnifiedUs`）。
    pub fn peer_to_unified_us(&self, peer: HostShortId, peer_mono_us: i64) -> Option<UnifiedTimestampUs>;
}
/// 无锁只读句柄（`Clone + Send + Sync`）：全 safe 的 seqlock（字段为 AtomicU64/AtomicU32），读重试直至 generation 稳定。
pub struct ClockReader { /* Arc<ClockShared> */ }
```

**消费者契约**：

| 消费者 | 调用 | 要求 | 越界降级 |
|---|---|---|---|
| M5 `UnifiedKeyMergeQueue` / `MotionLeaseArbiter` | `local_to_unified_us(hw_event_to_mono_us(ev))` | `uncertainty_us ≤ 4000`；$\mathcal K(e)$ 的 $\tilde t_{\text{unified}}$ 比较窗取 $\varepsilon_i+\varepsilon_j$ | 超限回退现网「ε 窗内 Mac 优先」规则 |
| M7 `LocalSyncDelayLine` / `PiAsrcV2` | `unified_to_local_us(T_play − L_hw)` | `uncertainty_us ≤ 1000` 为「紧同步」；Epoch 切换由 `EPOCH_PENDING`/`SLEWING` 提示 | 超限 `BestEffort` + 手动声学偏移 |

**性能与线程契约**：`ClockSnapshot::local_to_unified_us` ≤ 15 ns，`ClockReader::snapshot` ≤ 30 ns，均无堆分配、无系统调用、无锁等待（可在 CoreAudio/WASAPI 回调内调用）；引擎本体仅由 `runtime-actor`/`net-io` 单线程驱动；`generation` 单调递增，读者观察到的 `epoch_id` 非递减；`unified_ref_us` 在 Epoch 切换点由定理 4.1 保证连续。**Golden 向量**：`ClockSnapshot{local_ref=1_000_000, unified_ref=4_000_000, skew_ppb=+37_500}`：`local_to_unified(11_000_000) = 14_000_375`，`unified_to_local(14_000_375) = 11_000_000`。


---

## 5. 跨设备音频零回声同步播放与无锁混音引擎（M7 — 重点攻坚）

本章规定 `crates/midisplay-audio`（M7）的完整架构、数学模型、实时 DSP 管线、四端硬件延迟采集协议与 `MDA2` 线协议。设计目标是在**单端独播极低延迟（有线 `18–24 ms`、本机默认输出直通 `0 ms / 0% CPU`）**与**多端同播同一音源声学入耳偏差 $|\Delta T_{\text{acoustic}}| \le 1.5\text{–}2.0\text{ ms}$（零重影回声、零梳状滤波）**之间实现毫秒级无感切换，并全量承接既有 [AUDIO_MIXER_SPEC.md](AUDIO_MIXER_SPEC.md) 的分布式 CRDT 混音语义、硬件/数字防平方衰减与耳机拔出防社死熔断不变量。

---

### 5.1 现网多端同播回声（Slapback Echo / Comb Filtering）五大根因定量解剖

#### 5.1.1 心理声学回声感知边界与现网实测链路分解

在同一物理房间内，当音源主机 $H_m$ 的音频同时经由两台及以上发声端点（例如 `MacBook 内置扬声器 + Windows 桌面音响` 或 `有线主机 + AirPods/蓝牙音箱`）对外辐射时，人类听觉系统对双声源直达波到达时间差（Inter-Device Arrival Skew, $\Delta t = |T_{\text{acoustic}, a} - T_{\text{acoustic}, b}|$）存在明确的物理与心理声学阈值：

| 到达时间差 $\Delta t$ | 物理声学与心理声学效应 | 典型主观听感 | MiDisplay M7 目标判定 |
|---|---|---|---|
| **$\Delta t \le 2.0\text{ ms}$** | 相干融合区（Coherent Fusion / 相当于桌面音箱距双耳差 $\le 68\text{ cm}$） | 声像凝聚、音色自然、完全无重影 | **合格（Sync Playout 稳态硬指标）** |
| **$2.0 < \Delta t \le 15.0\text{ ms}$** | 梳状滤波区（Comb Filtering，陷波间隔 $\Delta f = 1/\Delta t \approx 67\text{–}500\text{ Hz}$） | 金属罐头音、空洞染色、人声发虚 | **不合格（需校准或缩小抖动）** |
| **$15.0 < \Delta t \le 25.0\text{ ms}$** | Haas 优先效应临界破裂区（Precedence Effect Breakdown） | 鼓点与齿音双影模糊、声场撕裂 | **严重劣化** |
| **$\Delta t > 25.0\text{ ms}$** | 离散回声区（Discrete Slapback Echo） | 清晰可辨的“前后两个声音”重影回声 | **不可用（现网常态）** |

对当前 `dev` 分支（macOS `Core/Audio/*` + `App/AudioMixerCoordinator.swift` 与 Windows `AudioMixer*.{h,cpp}` + `AudioDspPipeline.h`）逐级追踪采样缓冲与线程边界，可得现网 4 种典型播放路径的端到端延迟分解：

| 延迟环节（单位：`ms`） | 路径 A：本机默认输出直出（快端） | 路径 B：远端有线 LAN（稳态） | 路径 C：远端 Wi-Fi / `awdl0` 尖峰后 | 路径 D：远端或本机蓝牙 A2DP 音箱/耳机 |
|---|---:|---:|---:|---:|
| OS 采集缓冲（ProcessTap / WASAPI Loopback） | `0`（直走 OS 混音） / `5–8`（非默认槽） | `5.0–10.0` | `5.0–10.0` | `5.0–10.0` |
| 用户态发送泵轮询抖动（`usleep(2000)` / `Sleep(2)`） | `0` / `0–2.0` | `1.0–2.0` | `1.0–2.0` | `1.0–2.0` |
| 单向网络传输（含 Wi-Fi 突发队列） | `0` | `0.3–1.5` | `4.0–45.0`（尖峰） | `0.5–15.0` |
| `AudioAdaptiveJitterBuffer` 乱序驻留（`reorderHoldDepth`） | `0` | `10.0`（2 包） | `20.0–30.0`（4–6 包） | `10.0–25.0` |
| 下游 Sink RingBuffer + `PiAsrcResampler` 棘轮堆积 | `0` / `10.0` | `10.0–18.0` | **`35.0–85.0`（棘轮锁死）** | `10.0–25.0` |
| 驱动输出管线（AUHAL / WASAPI 20ms 满灌 / A2DP 编解码） | `10.0–18.0` | `18.0–32.0` | `18.0–32.0` | **`120.0–180.0`** |
| **声学出声总延迟（相对采集时刻）** | **`10–18 ms`** | **`45–75 ms`** | **`83–204 ms`** | **`155–245 ms`** |
| **相对路径 A 的跨端到达差 $\Delta t$** | 基准 `0 ms` | **`+35–57 ms`（清晰回声）** | **`+73–186 ms`（严重重影）** | **`+145–227 ms`（彻底错位）** |

#### 5.1.2 现网源码级五大病灶精确诊断

1. **病灶一：音频数据面与 `PeerClockSync` 完全断联，快端零延迟抢跑直出**
   - **macOS 源码实证**：`macos/Sources/App/AudioMixerCoordinator.swift:L3247-L3261` 的 `runAudioPumpLoop(box:)` 从 `processTapCapture.ringBuffer` 读出 240 帧（5 ms）后，在同一循环迭代内**无任何播放时间轴延迟**地并发调用 `udpEngine.sendSystemAudioFrame(interleavedStereo240: stereoBuf)` 与 `for ring in localHostFeedRings { _ = ring.write(...) }`。本机声卡在 ~12 ms 后即出声，而对端主机必须历经网络 + 抖动缓冲 + 远端渲染管线（45–75 ms）才发声。
   - **Windows 源码实证**：`windows/AudioMixerProtocol.h:L657` 的 `ComputeWindowsDefaultOutputPolicy` 硬编码 `d.defaultSlotUsesLocalLoopback = false`，配合 `windows/AudioMixerEngine.cpp:L6139-L6142` 永久关闭默认渲染槽位的本机音源输入 `slot.sources[0]`。当 Windows 既是音源又是播放端之一时，其系统默认扬声器完全旁路混音器、由 `audiodg.exe` 以 `~10–15 ms` 抢跑直出，与远端形成不可消除的 `35–200 ms` 声学裂口。
   - **线协议实证**：`macos/Sources/Core/Audio/AudioMediaWireCodec.swift:L72` 的 `MDA1` 帧头虽携带发送端局部单调时钟 `captureMonotonicUs`，但接收端仅将其用于 RFC 3550 相对到达抖动估算（`AudioUdpMediaEngine.swift:L298-L301`），从未映射至跨机公共时钟轴，更无全局播放目标时刻（PTS）。

2. **病灶二：`PiAsrcResampler` 早产开闸（Priming Defect）叠加单向延迟棘轮效应（Asymmetric Underrun Latency Ratchet）**
   - **早产开闸**：`macos/Sources/Core/Audio/AudioDspPipeline.swift:L287-L308` 与 `windows/AudioDspPipeline.h:L255-L278` 在 `!primed` 分支中仅弹出 **1~3 个样本（`0.02–0.06 ms`）** 即刻置 `primed = true` 开闸消费，未等待环形缓冲区蓄水至目标水位 `targetLevelMs`（480~1056 帧）。开闸后首个网络包间隙即刻诱发欠载。
   - **单向棘轮**：欠载发生时（`AudioDspPipeline.swift:L329-L335`、`windows/AudioDspPipeline.h:L299-L302`），重采样器将末样本按 `0.95` 系数软衰减造出假帧推向 DAC（消费时间向前推进了 $\Delta t_{\text{under}}$），**但对稍后迟到的真实网络音频包不丢弃、全盘压入下游 RingBuffer**。结果每一次瞬态网络停顿都像单向棘轮一样把真实音频队列的绝对水位永久垫高 $\Delta t_{\text{under}}$，在 Wi-Fi 环境下短短数分钟内可累积 `50–120 ms` 额外延迟。

3. **病灶三：超慢压摆率与无上限缓存导致突发尖峰 `60–75 s` 无法排空**
   - `PiAsrcResampler` 全局锁定 `defaultMaxRatioDeviation = 0.0015`（`±1500 ppm`）、`defaultMaxSlewPpmPerSec = 50.0`（`50 ppm/s`）、`defaultKp = 1.5e-5`、`defaultKi = 2.0e-7`、`defaultEmaTauSeconds = 2.0 s`（`AudioDspPipeline.swift:L185-L189`，`windows/AudioDspPipeline.h:L166-L169`）。
   - 定量计算：当 `awdl0`（macOS AirDrop/接力通道扫描）诱发单次 `40 ms` 网络突发堆积时，仅将速率从 `0` 爬坡至 `+1500 ppm` 即需 $1500 / 50 = 30\text{ s}$（期间仅排空 $\frac{1}{2}\times 1.5\text{ ms/s}\times 30\text{ s} = 22.5\text{ ms}$）；排至 `0 ms` 时已达 `44 s`，且由于饱和积分器叠加 `50 ppm/s` 慢刹车，反向过冲 `-22~-26 ms` 再次触发欠载与棘轮，全过程需 **`60–75 s` 以上** 才可能勉强稳态。同时 `CoreAudioDirectedOutputSink.slotRingCapacityFrames = 8192`（`170.67 ms`，`CoreAudioDirectedRenderer.swift:L257`）与 Windows `kRingCapacityFrames = 4096`（`85.33 ms`，`AudioMixerEngine.cpp:L82`）缺乏上限硬跳帧/交叉淡化泄压阀，允许延迟长时段滞留在百毫秒级。

4. **病灶四：上游 JitterBuffer 目标水位与下游 Sink PI-ASRC 彻底脱节**
   - `AudioAdaptiveJitterBuffer`（`AudioUdpMediaEngine.swift:L434-L452`）动态维护 `targetLevelMs`（有线 `10 ms` / 优质 Wi-Fi `20–25 ms` / 拥塞 Wi-Fi `35–60 ms`），但 `drainReadyFrames()`（`L390`、调用点 `L1381`）在网络包连续到达时即刻把所有有序包无控冲刷进下游 Sink RingBuffer。
   - 下游 `CoreAudioDirectedOutputSink.setSourceTargetLevelMs(sourceId:targetLevelMs:)`（`CoreAudioDirectedRenderer.swift:L527`）在全仓生产代码中**零调用**（仅在单测 `AudioHalLifecycleAndLoggingTests.swift:L628` 出现过一次），导致下游 PI-ASRC 目标水位死锁在初始化硬编码 `10.0 ms`（`CoreAudioDirectedRenderer.swift:L379, L389, L2000`）。

5. **病灶五：四端硬件/驱动/蓝牙输出管线延迟盲飞 + 发送泵轮询抖动**
   - Windows WASAPI 渲染槽采用 `IAudioClient::Initialize(AUDCLNT_SHAREMODE_SHARED, ..., bufferDurationHns = 200000 /* 20 ms */, ...)` 且在 `Start()` 前强制 **100% 静音满灌全部 20 ms 缓冲区**（`windows/AudioMixerEngine.cpp:L3883-L3956`），无条件凭空多垫 `10–20 ms` 死延迟。
   - 双端均未读取 CoreAudio `DeviceLatency + SafetyOffset + StreamLatency + BufferFrameSize` 或 WASAPI `IAudioClock::GetPosition` 真实硬件延迟，对蓝牙 A2DP（`120–180 ms`）与 HDMI/DP 电视功放（`35–80 ms`）更是完全盲飞。
   - 双端音频发送泵均使用 `2 ms` 用户态轮询睡眠（macOS `AudioMixerCoordinator.swift:L3348` `usleep(2_000)`；Windows `AudioMixerEngine.cpp:L5199-L5211` `WaitForSingleObject(..., 2u)`），持续引入 `0–2 ms` 随机发送相位抖动。

---

### 5.2 多端公共播放时间轴（Sync Playout）完整数学模型与零回声对齐定理

为从根源消灭回声，M7 彻底废除“收到即播、本机抢跑”的自由奔跑模式，改为基于第 4 章 M2 `UnifiedClockEngine` 的**全网统一声学呈现时间戳（Unified Acoustic Presentation Timestamp, PTS）调度模型**。

#### 5.2.1 活跃同步接收组与动态全局延迟预算 $D_{\text{group}}(S_m)$

对任一音源流 $S_m$（例如主机 $H_m$ 的系统音频，或当前全局激活麦克风），定义其活跃物理播放接收组：

$$\mathcal{G}(S_m) = \Bigl\{ (h_k, o_{k,j}) \;\Big|\; \text{Route}(S_m \to o_{k,j}) = \text{active} \;\land\; \neg\text{muted}(o_{k,j}) \;\land\; \text{online}(o_{k,j}) \Bigr\}$$

其中 $(h_k, o_{k,j})$ 表示位于主机 $h_k$（**可以等于音源本机 $h_m$**）上的第 $j$ 个物理音频输出端点。每个端点周期性（每 `500 ms` 或路径变化时立即）通过控制面报文上报其**端到端接收准备预算元组**，由音源宿主 $h_m$ 计算该同步组的动态公共延迟预算 $D_{\text{group}}(S_m)$（单位：微秒，下式统一以毫秒表述便于工程对照）：

$$D_{\text{group}}(S_m) = \min\!\Biggl( D_{\max},\; \max_{(h_k, o_{k,j}) \in \mathcal{G}(S_m)} \Bigl( L_{\text{cap}, m} + L_{\text{net}, m \to k}^{\text{p99}} + L_{\text{jitter}, m \to k} + L_{\text{hw}, (k,j)} + L_{\text{cal}, (k,j)} \Bigr) + \Delta_{\text{margin}} \Biggr)$$

各项物理含义与工程取值边界如下：

| 符号 | 含义 | 采集/计算来源 | 典型值 |
|---|---|---|---|
| $L_{\text{cap}, m}$ | 音源端采集与打包分帧延迟 | `ProcessTap / WASAPI Loopback` 采集周期 + 5 ms 成帧时长（`0 ms` 若事件驱动零等待） | `5.0–10.0 ms` |
| $L_{\text{net}, m \to k}^{\text{p99}}$ | 音源 $h_m$ 到目标 $h_k$ 的单向传输保守 P99 上界 | 由 M2 `UnifiedClockEngine::path_stats()` 计算 `rtt_p99_us / 2 + uncertainty_us`（覆盖上下行不对称界）；本机 $k=m$ 时严格为 `0 ms` | 有线 `0.5–1.5 ms`；Wi-Fi `6–18 ms` |
| $L_{\text{jitter}, m \to k}$ | 抗乱序与突发吸收抖动余量 | $\max(2.5 \cdot J_{\text{RFC3550}},\, J_{\text{spike\_ewma}})$；本机 $k=m$ 为 `0 ms` | 有线 `4–6 ms`；Wi-Fi `12–22 ms` |
| $L_{\text{hw}, (k,j)}$ | 端点 $(k,j)$ 驱动至 DAC 物理转换管线延迟 | §5.4 四端原生硬件延迟 API 实时采集值（见表 5.4） | CoreAudio/WASAPI `10–22 ms`；A2DP `130–185 ms` |
| $L_{\text{cal}, (k,j)}$ | 端点空气/功放/蓝牙残余校准偏置 | 用户手动微调或 §5.4.2 脉冲自动校准持久化值 `userAcousticOffsetMs` | `[-250.0, +250.0] ms`（默认 `0`） |
| $\Delta_{\text{margin}}$ | 实时回调调度与相位保护余量 | 有线 `4.0 ms`，Wi-Fi `6.0 ms` | `4.0–6.0 ms` |
| $D_{\max}$ | 全局同步延迟硬上限保护（`maxSyncGroupDelayMs`） | 防止异常蓝牙或劣质跨网端点将交互体验拖至音画脱节 | **`350.0 ms`**（超限端点弹出弱同步告警并降级独立播放） |

- **典型场景动态预算 $D_{\text{group}}$ 量化基准**：
  - **有线双机（MacBook + Windows 有线音响/耳机）**：$L_{\text{cap}} \approx 6 + L_{\text{net}} \approx 1 + L_{\text{jitter}} \approx 5 + L_{\text{hw}} \approx 16 + \Delta_{\text{margin}} = 4 \implies D_{\text{group}} \approx \mathbf{32\text{–}45\text{ ms}}$。
  - **5GHz Wi-Fi 双机同播**：$L_{\text{cap}} \approx 7 + L_{\text{net}} \approx 10 + L_{\text{jitter}} \approx 16 + L_{\text{hw}} \approx 18 + \Delta_{\text{margin}} = 6 \implies D_{\text{group}} \approx \mathbf{55\text{–}75\text{ ms}}$。
  - **混合蓝牙音箱/AirPods 同步组**：蓝牙端 $L_{\text{hw}} + L_{\text{cal}} \approx 150\text{–}190\text{ ms} \implies D_{\text{group}} \approx \mathbf{160\text{–}220\text{ ms}}$（同组有线/本机扬声器自动在内存延迟线精确等待 ~140 ms 后与蓝牙音箱同毫秒发声，音画对口型误差仍控制在影视容忍域内）。
  - **防抖滞回策略**：$D_{\text{group}}$ 向上扩张（慢端点加入或网络骤恶化）在 `50 ms` 内立即响应防欠载；向下收缩（网络恢复或蓝牙断开）需连续保持 `5.0 s` 低于当前预算至少 `4.0 ms` 后再以 `≤ 2 ms/s` 缓慢回落，避免同步组延迟频繁震荡。

#### 5.2.2 统一声学目标时刻与快端延迟线（`LocalSyncDelayLine`）方程

设第 $n$ 个 5 ms 音频帧（240 立体声样本 @ 48 kHz）在音源主机 $h_m$ 采集回调捕获时的本机单调时间戳为 $t_{\text{cap}, m}(n)$（精确对应帧首样本进入硬件/ProcessTap ADC/Loopback 的时刻）。音源端调用 M2 `UnifiedClockEngine` 将其投影到全网统一时钟轴：

$$\hat{T}_{\text{cap\_unified}}(n) = \text{ClockSnapshot::local\_to\_unified\_us}\bigl(t_{\text{cap}, m}(n)\bigr) = t_{\text{cap}, m}(n) + \Theta_m\bigl(t_{\text{cap}, m}(n)\bigr)$$

并将 $\bigl(\hat{T}_{\text{cap\_unified}}(n),\, D_{\text{group}}(S_m),\, \text{sync\_epoch}\bigr)$ 同时写入发出到网络的 `MDA2` 40B 帧头与本机 `LocalSyncDelayLine` 锚点槽。该帧在全网任意发声端点 $(h_k, o_{k,j}) \in \mathcal{G}(S_m)$（**严格包含音源本机 $k = m$！**）的目标**声波出喇叭时刻**唯一确定为：

$$T_{\text{acoustic}}(n) = \hat{T}_{\text{cap\_unified}}(n) + D_{\text{group}}(S_m)$$

节点 $h_k$ 将全局声学时刻逆投影回本地单调时钟，得到该帧首样本应当穿透物理喇叭振膜（DAC 输出 + 功放/空气延迟后）的本地目标时刻 $t_{\text{dac\_out}, (k,j)}(n)$，并扣除本端点已测硬件延迟 $L_{\text{hw}, (k,j)}$ 与声学校准偏置 $L_{\text{cal}, (k,j)}$，算出在当前音频渲染回调时刻 $t_{\text{now}, k}$（或平台提供的精确下一次回调输出锚点 `dac_output_mono_us`）所需的**精确排队保持时长 $\Delta_{\text{hold}, (k,j)}(n)$**：

$$t_{\text{dac\_out}, (k,j)}(n) = \text{UnifiedToLocal}_k\bigl(T_{\text{acoustic}}(n)\bigr)$$

$$\Delta_{\text{hold}, (k,j)}(n) = t_{\text{dac\_out}, (k,j)}(n) - L_{\text{hw}, (k,j)} - L_{\text{cal}, (k,j)} - t_{\text{now}, k}$$

- **快端（如音源本机 $k=m$，网络延迟 `0 ms`，本机声卡 `L_hw = 12 ms`，而全组 $D_{\text{group}} = 42\text{ ms}$）**：$\Delta_{\text{hold}} \approx 42 - 6 - 12 = +24\text{ ms}$。本机 `LocalSyncDelayLine` 将采集样本在无锁环形内存延迟线中精确寄存 `24 ms`（`1152` 帧），再喂入本机渲染回调——彻底消除本机抢跑！
- **慢端（决定 $D_{\text{group}}$ 的瓶颈端点）**：$\Delta_{\text{hold}} \approx \Delta_{\text{margin}}$（`4–6 ms`），仅保留最小相位安全垫，绝不引入多余等待。
- **闭环相位误差定义**：在每次音频回调已知精确下一次 DAC 呈现时刻 $t_{\text{render\_cb}, k}$（已含本周期 `L_hw`）时，取出队首样本的理论声学时刻 $t_{\text{target}}(n) = t_{\text{dac\_out}, (k,j)}(n) - L_{\text{cal}, (k,j)}$，瞬时播放相位误差定义为：

$$\Delta e_{(k,j)}(n) = t_{\text{render\_cb}, k} - t_{\text{target}}(n)$$

当 $\Delta e > 0$（本机播慢了/缓冲区过满滞后于全局时间轴），§5.5 三区 `PiAsrcV2` 令重采样步长 $r > 1.0$ 轻微加速追赶；当 $\Delta e < 0$（本机播快了/超前于全局时间轴），令 $r < 1.0$ 轻微减速等待。

```mermaid
flowchart LR
    CAP["音源采集 (ProcessTap / WASAPI)"] --> CLK["M2 LocalToUnified 标定 T_cap"]
    CLK --> BUDGET["同步组预算 D_group(S_m)"]
    BUDGET -->|"本机快端 (网络 0ms)"| DELAY["LocalSyncDelayLine (精确寄存 Delta_hold)"]
    BUDGET -->|"远端节点 (MDA2 40B 头)"| NET["UDP 49530 单端口复用 + JitterBuffer"]
    DELAY --> ASRC1["本机 PiAsrcV2 + SoftKneeLimiter"]
    NET --> ASRC2["远端 PiAsrcV2 + SoftKneeLimiter"]
    ASRC1 --> HW1["本机硬件管线 L_hw,1 + L_cal,1"]
    ASRC2 --> HW2["远端硬件管线 L_hw,2 + L_cal,2"]
    HW1 --> EAR["双耳声学融合 T_acoustic (Delta_t <= 1.5~2.0ms)"]
    HW2 --> EAR
```

#### 5.2.3 形式化定理与证明：跨设备声学到达偏差上界定理

> **定理 5.1（Inter-Device Acoustic Skew Bound Theorem）**
> 设音源 $S_m$ 处于 `SyncPlayoutLocked` 稳态，任意两台同播节点 $(h_a, o_{a,i}),\, (h_b, o_{b,j}) \in \mathcal{G}(S_m)$ 在共同采样率 $f_s = 48\text{ kHz}$ 下运行 M2 `UnifiedClockEngine` 与 M7 `PiAsrcV2` 闭环调度。若满足以下三项可观测边界条件：
> 1. **统一时钟差分残差**：任意两节点相对统一参考时钟的逆投影差分误差满足 $|\varepsilon_{\text{clock}, a} - \varepsilon_{\text{clock}, b}| \le \epsilon_{\text{clk}}$（有线直连/千兆 LAN 下 $\epsilon_{\text{clk}} = 0.5\text{ ms}$；5GHz Wi-Fi 稳态下 $\epsilon_{\text{clk}} = 1.0\text{ ms}$）；
> 2. **三区 `PiAsrcV2` Zone A 稳态锁相差分误差**：两节点重采样闭环稳态相位跟踪残差满足 $|\varepsilon_{\text{asrc}, a} - \varepsilon_{\text{asrc}, b}| \le 0.3\text{ ms}$（单端稳态误差 $|\varepsilon_{\text{asrc}, k}| \le 0.15\text{ ms}$，含插值核分数样本群时延抖动 `< 0.02 ms`）；
> 3. **硬件管线延迟采集与校准差分误差**：每端点经 §5.4 硬件 API 采集与声学校准后的残余误差满足 $|\varepsilon_{\text{hw}, k}| = |\hat{L}_{\text{hw}, k} + L_{\text{cal}, k} - L_{\text{hw}, k}^{\text{true}}| \le 0.35\text{ ms}$，双端差分上界 $|\varepsilon_{\text{hw}, a} - \varepsilon_{\text{hw}, b}| \le 0.7\text{ ms}$；
>
> 则同一音频帧 $n$ 在两台设备物理扬声器振膜处的真实声波出射时间差 $\Delta T_{\text{acoustic}}(n) = \bigl|T_{\text{true\_out}, a}(n) - T_{\text{true\_out}, b}(n)\bigr|$ 严格满足：
> $$\Delta T_{\text{acoustic}}(n) \le \begin{cases} 1.5\text{ ms} & (\text{有线 LAN / 雷电直连}) \\ 2.0\text{ ms} & (\text{5GHz Wi-Fi 稳态}) \end{cases}$$
> 严格落在心理声学相干融合区（$\le 2.0\text{ ms}$），在数学上**彻底消灭离散重影回声与可闻梳状滤波**。

**证明**：
对任意节点 $k \in \{a, b\}$，其真实物理发声时刻 $T_{\text{true\_out}, k}(n)$ 由实际送入 DAC 的真实物理时刻 $T_{\text{true\_feed}, k}(n)$ 与真实物理管线总延迟 $L_{\text{hw}, k}^{\text{true}}$ 之和构成：

$$T_{\text{true\_out}, k}(n) = T_{\text{true\_feed}, k}(n) + L_{\text{hw}, k}^{\text{true}}$$

由于 `PiAsrcV2` 在本地单调时钟域将喂入时刻闭环锁定至 $t_{\text{feed\_target}, k}(n) = \text{UnifiedToLocal}_k(T_{\text{acoustic}}(n)) - (\hat{L}_{\text{hw}, k} + L_{\text{cal}, k})$，并伴随闭环跟踪残差 $\varepsilon_{\text{asrc}, k}$：

$$t_{\text{feed}, k}(n) = \text{UnifiedToLocal}_k\bigl(T_{\text{acoustic}}(n)\bigr) - \bigl(\hat{L}_{\text{hw}, k} + L_{\text{cal}, k}\bigr) + \varepsilon_{\text{asrc}, k}$$

将本地单调时刻 $t_{\text{feed}, k}(n)$ 通过客观物理时间映射 $\Phi_k(\cdot)$ 投影至物理时间轴。由 M2 时钟估计误差定义 $\Phi_k(\text{UnifiedToLocal}_k(T)) = T + \varepsilon_{\text{clock}, k}$，且在单次管线深度（$\le 200\text{ ms}$）内晶振残留斜率误差 $|\Delta\alpha_k| < 2\text{ ppm}$ 对局部延迟项的乘性畸变 $|\Delta\alpha_k \cdot \hat{L}_{\text{hw}, k}| < 0.0004\text{ ms}$（高阶无穷小可忽略），代入得：

$$T_{\text{true\_feed}, k}(n) = T_{\text{acoustic}}(n) + \varepsilon_{\text{clock}, k} - \bigl(\hat{L}_{\text{hw}, k} + L_{\text{cal}, k}\bigr) + \varepsilon_{\text{asrc}, k}$$

记硬件估计误差 $\varepsilon_{\text{hw}, k} = \hat{L}_{\text{hw}, k} + L_{\text{cal}, k} - L_{\text{hw}, k}^{\text{true}}$，代回 $T_{\text{true\_out}, k}(n)$ 消去硬件真值项：

$$T_{\text{true\_out}, k}(n) = T_{\text{acoustic}}(n) + \varepsilon_{\text{clock}, k} + \varepsilon_{\text{asrc}, k} - \varepsilon_{\text{hw}, k}$$

注意到公共目标时刻 $T_{\text{acoustic}}(n) = \hat{T}_{\text{cap\_unified}}(n) + D_{\text{group}}(S_m)$ 对同步组内任意节点 $a, b$ **完全相同**（音源端时钟投影误差对组内所有节点产生同一共模平移，在差分中精确抵消）。两节点相减并应用三角不等式：

$$\begin{aligned}
\Delta T_{\text{acoustic}}(n) &= \bigl|T_{\text{true\_out}, a}(n) - T_{\text{true\_out}, b}(n)\bigr| \\
&= \bigl|(\varepsilon_{\text{clock}, a} - \varepsilon_{\text{clock}, b}) + (\varepsilon_{\text{asrc}, a} - \varepsilon_{\text{asrc}, b}) - (\varepsilon_{\text{hw}, a} - \varepsilon_{\text{hw}, b})\bigr| \\
&\le |\varepsilon_{\text{clock}, a} - \varepsilon_{\text{clock}, b}| + |\varepsilon_{\text{asrc}, a} - \varepsilon_{\text{asrc}, b}| + |\varepsilon_{\text{hw}, a} - \varepsilon_{\text{hw}, b}|
\end{aligned}$$

代入三项边界条件即得严格最坏代数上界：
- **有线 LAN / 雷电直连**：$\Delta T_{\text{acoustic}}(n) \le 0.5\text{ ms} + 0.3\text{ ms} + 0.7\text{ ms} = \mathbf{1.5\text{ ms}}$（独立零均值误差 RSS 典型值 $\sqrt{0.5^2 + 0.3^2 + 0.7^2} \approx 0.91\text{ ms}$）；
- **5GHz Wi-Fi 稳态**：$\Delta T_{\text{acoustic}}(n) \le 1.0\text{ ms} + 0.3\text{ ms} + 0.7\text{ ms} = \mathbf{2.0\text{ ms}}$（RSS 典型值 $\sqrt{1.0^2 + 0.3^2 + 0.7^2} \approx 1.26\text{ ms}$）。

因此任意两台同播设备的声波到达时间差严格约束在 `1.5–2.0 ms` 相干融合窗口内，证毕。 $\blacksquare$

---

### 5.3 单端独播（Solo Ultra-Low-Latency）与多端同播（Sync Playout）无缝切换状态机

绝对不能为了让“多端同播”无回声，就把“只用一台设备听歌/打游戏”的单端场景也无谓拖慢到 `50–180 ms`。M7 内核为每个音源 $S_m$ 独立维护 4 态同步播放模式状态机：

```mermaid
stateDiagram-v2
    [*] --> DirectHardwareBypass: 仅本机默认输出活跃且无远端订阅

    DirectHardwareBypass --> SoloManagedLowLatency: 切至单台远端输出 或 单台本机非默认输出
    DirectHardwareBypass --> SyncGroupTransitioning: 第2台发声端点加入 (|G(S_m)| >= 2)

    SoloManagedLowLatency --> DirectHardwareBypass: 路由收敛回仅本机默认输出
    SoloManagedLowLatency --> SyncGroupTransitioning: 新增发声端点加入 (|G(S_m)| >= 2)

    SyncGroupTransitioning --> SyncPlayoutLocked: 所有端点 |Delta_e| <= 1.5ms 且持续 200ms
    SyncGroupTransitioning --> SoloManagedLowLatency: 过渡期间退回单端点 (|G(S_m)| == 1)
    SyncGroupTransitioning --> DirectHardwareBypass: 过渡期间收敛回仅本机默认输出

    SyncPlayoutLocked --> SyncGroupTransitioning: 慢速蓝牙加入/退出 或 网络抖动致 |Delta_D_group| > 4ms
    SyncPlayoutLocked --> SoloManagedLowLatency: 退回单台非默认/远端输出 (|G(S_m)| == 1)
    SyncPlayoutLocked --> DirectHardwareBypass: 仅剩本机默认输出且确认零远端流
```

各状态精确运行特征：

1. **`DirectHardwareBypass`（单机默认直通态）**：
   - 触发条件：$\mathcal{G}(S_m) = \{(h_m, o_{m,\text{default}})\}$ 且该输出未被其他远端音源复用，同时无开启外放 AEC 参考流需求。
   - 行为：停止 `ProcessTap` / `WASAPI Loopback` 与 `LocalSyncDelayLine`，音频由 OS 声卡直出——**附加延迟 `0 ms`、CPU 占用 `0%`、零音频内核内存占用**。
2. **`SoloManagedLowLatency`（单端独播极低延迟态，$|\mathcal{G}(S_m)| = 1$）**：
   - 触发条件：仅 1 台远端输出（如 Windows 声音独家推往 Mac AirPods）或仅 1 台本机非默认输出发声。
   - 行为：`MDA2` 帧头置 `SYNC_MODE_GROUP = 0`、`GroupPlayoutDelayUs = 0`；远端不施加跨端等待预算，仅保持最小防抖水位（有线 `6–8 ms` + 低周期 WASAPI/AUHAL 缓冲），实现**有线端到端 `18–24 ms` 超低延迟**，满足电竞游戏与实时剪辑对口型需求。
3. **`SyncGroupTransitioning`（无爆音建库/缩库过渡态）**：
   - 当第 2 台发声设备加入（$|\mathcal{G}(S_m)|: 1 \to 2$），或组内慢速蓝牙设备上下线导致目标 $D_{\text{group}}$ 发生偏移 $\Delta D = D_{\text{group}}^{\text{new}} - D_{\text{group}}^{\text{old}}$ 时触发。
   - **严禁瞬间插入静音造成断流，严禁直接跳读指针制造爆音（Click/Pop）！** 快端 `LocalSyncDelayLine` 与各端渲染器严格按偏移幅值自动选择双策略之一：
     - **策略 A — 小幅漂移调整（$|\Delta D| \le 20\text{ ms}$，例如网络抖动预算小幅调整 `4–18 ms`，低于 §5.5 Zone C `25 ms` 硬跳变门限）**：复用 §5.5 Zone B 的**无感有界时间拉伸斜坡（Bounded Time-Stretch Ramp）**，最大频偏严格限制在 `±3500 ppm`（`±0.35%`，音高偏移 `≤ 6.05 cents`，人耳完全不可察，避免 `-2.5%` / `-44 cents` 明显走调），在数秒内无丢字、无断流地自然完成延迟线微调并回调至 $r = 1.0$ 锁相进入 `SyncPlayoutLocked`。
     - **策略 B — 中/大幅阶跃（$|\Delta D| > 20\text{ ms}$，例如第二台主机首次加入 $D_{\text{group}}: 14\text{ ms} \to 42\text{ ms}$［$\Delta D = +28\text{ ms}$］或 180 ms 蓝牙音箱突然加入同步组）**：同步组在 `50 ms` 内自增 `sync_epoch` 并在 `MDA2` 中置位 `SYNC_STEP_CROSSFADE`（`0x02`），各已播放端点立即绕过 Zone C 5 ms 短跳帧，直接执行更柔顺的 **80 ms（$N_{\text{xf}} = 3840$ 帧 @ 48 kHz）等功率余弦双读指针交叉淡化（Dual-Pointer Equal-Power Cosine Crossfade）**：
       $$y[i] = x_{\text{old}}[r_{\text{old}} + i] \cdot \cos\!\left(\frac{\pi i}{2 N_{\text{xf}}}\right) + x_{\text{new}}[r_{\text{new}} + i] \cdot \sin\!\left(\frac{\pi i}{2 N_{\text{xf}}}\right), \quad i = 0, 1, \dots, N_{\text{xf}}-1$$
       其中 $r_{\text{old}}$ 为当前旧相位读指针，$r_{\text{new}}$ 为精确对齐新 $D_{\text{group}}^{\text{new}}$ 的目标读指针（若缓冲深度不足以回退至 $r_{\text{new}}$，则先由 $r_{\text{old}}$ 余弦淡出至 `0` 并在静音谷底等待差值毫秒后从 $r_{\text{new}}$ 等功率淡入）。由于 $\cos^2\theta + \sin^2\theta \equiv 1$，过渡过程声压能量恒定、**听感零咔嗒声（Zero Audible Click/Pop）**。
4. **`SyncPlayoutLocked`（多端全员锁相态，$|\mathcal{G}(S_m)| \ge 2$）**：
   - 全组端点均已收敛至 $|\Delta e| \le 1.5\text{ ms}$，由 Zone A 低相噪 PI-ASRC 维持全天候 `±0.25 ms` 稳定跟踪。

#### 5.3.1 Windows 本机默认扬声器参与多端同播时的闭环接管机制

现网 Windows 在 `windows/AudioMixerProtocol.h:L657` 禁用 `defaultSlotUsesLocalLoopback` 的唯一历史原因是避免 `audiodg.exe` 直出声与 MiDisplay 混音重播声在同一个默认扬声器上叠加成双份重影。在 M7 中，只要本机默认扬声器进入多端同播组（$|\mathcal{G}(S_{\text{win}})| \ge 2$ 且 $(h_{\text{win}}, o_{\text{win,default}}) \in \mathcal{G}(S_{\text{win}})$），必须阻断第三方应用 `0 ms` 抢跑直出，并由 MiDisplay 专属渲染会话注入经 `LocalSyncDelayLine` 精确延时后的音频流：

1. **优先路径（Zero-Driver-Dependency Per-Session Mute + Process Loopback）**：
   - 使用 Windows 10 2004+ `ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK)` 以 `PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE`（排除 `MiDisplay.exe` 自身 PID 树）采集本机全部其他应用的原始系统音频，确保绝不产生回环啸叫；
   - 通过 `IAudioSessionManager2::GetSessionEnumerator` 枚举默认输出端点上所有非 `kMiDisplayRenderAudioSessionGuid` 的活跃 `IAudioSessionControl2` 会话，记录其静音前原状态至崩溃恢复 WAL 文件（`%LOCALAPPDATA%\MiDisplay\audio_session_wal.json`，含进程 PID 与创建时间防复用误恢复），随后通过 `ISimpleAudioVolume::SetMute(TRUE, &kMiDisplaySessionGuardContext)` 静音第三方应用直出通道，并注册 `IAudioSessionNotification::OnSessionCreated` 实时拦截新启动 App；
   - 同时将 `defaultSlotUsesLocalLoopback` 动态切为 **`true`**，在默认端点上由 `kMiDisplayRenderAudioSessionGuid`（强制 `SetMute(FALSE)` + `SetMasterVolume(1.0f)`）渲染经 `LocalSyncDelayLine` 精确对齐 $T_{\text{acoustic}}(n)$ 的本机延迟流（以及叠加的远端混音流）。
2. **回退路径（当驱动级静音导致 Process Loopback 静音时）**：
   - 延续现有 `LoopbackMuteSurvivabilityProbe`（`windows/AudioMixerEngine.cpp:L3414-L3442`）在 `200 ms` 内自动探测采集电平；若检测到特定声卡驱动在会话静音后切断了 Process Loopback 信号，自动回退至现有 3 级本地静音策略（若已装微软签名虚拟 Sink 如 VB-Cable 则无感停车，否则在 UI 状态快照标记 `degraded_local_sync_bypass = true` 并给出非侵入式引导提示）。
3. **退出与崩溃自愈**：正常退出、退回 `DirectHardwareBypass` 或服务异常重启读取 WAL 时，100% 原子恢复所有被接管会话的原始静音状态；macOS 侧则直接利用 `CATapDescription.muteBehavior = .mutedWhenTapped`（`CAP_SYS_AUDIO_LOCAL_MUTE`）原生一步静默原应用直出，同时由 `CoreAudioDirectedOutputSink` 播放 `LocalSyncDelayLine` 对齐流。

---

### 5.4 四端硬件输出延迟自动采集与蓝牙声学回环微调校准

要让定理 5.1 中的硬件估计残差 $|\varepsilon_{\text{hw}}| \le 0.35\text{ ms}$ 成立，各平台薄壳必须在每次设备打开、采样率/缓冲区变更或热重配（如 AirPods `A2DP <-> HFP`）后，通过 `md_audio_update_endpoint_latency(handle, endpoint_slot, hw_latency_us)` 向 `midisplay-audio` 实时上报精确硬件延迟 $L_{\text{hw}}$。

#### 5.4.1 四端原生系统 API 硬件延迟采集公式表

| 平台与音频框架 | 硬件管线总延迟 $L_{\text{hw}}$ 精确计算公式与系统 API | 回调输出时间戳锚定方式 | 典型采集值 & 备注 |
|---|---|---|---|
| **macOS** (`CoreAudio` / `AUHAL`) | $$L_{\text{hw}} = \frac{D_{\text{dev}} + D_{\text{safe}} + D_{\text{stream}} + N_{\text{buf}}}{f_s} \cdot 10^6\ (\mu\text{s})$$ 查询 `kAudioDevicePropertyLatency` ($D_{\text{dev}}$)、`kAudioDevicePropertySafetyOffset` ($D_{\text{safe}}$)、`kAudioStreamPropertyLatency` ($D_{\text{stream}}$, Scope `Output`)、`kAudioDevicePropertyBufferFrameSize` ($N_{\text{buf}}$) | 读取 `AURenderCallback` 入参 `inTimeStamp->mHostTime`（`mach_absolute_time` 基），经每回调采样的 `(mach_continuous_time - mach_absolute_time)` 差值与 `mach_timebase_info` 128-bit 桥接为与 M2 同轴的单调连续微秒 `dac_output_mono_us` | 内置扬声器 `~10–14 ms`；USB DAC `~8–16 ms`；AirPods A2DP 系统上报 `~110–160 ms`（常偏低 `15–35 ms`，需 §5.4.2 补偿） |
| **Windows** (`WASAPI Shared`) | **废弃现网 20 ms 100% 静音满灌**（`AudioMixerEngine.cpp:L3883-L3956`）；优先 `QueryInterface(IAudioClient3)` 调用 `GetSharedModeEnginePeriod` 获取 `defaultPeriodInFrames`（低至 `128–480` 帧即 `2.67–10 ms`），以 `InitializeSharedAudioStream(..., defaultPeriodInFrames, ...)` 启动；实测微秒延迟由 `IAudioClock::GetFrequency(&freq)` 与 `GetPosition(&devPos, &qpcPos)` 统一单位解算：$$L_{\text{hw}} = \frac{N_{\text{written}} - \text{devPos}\cdot f_s / \text{freq}}{f_s}\cdot 10^6 + \frac{L_{\text{stream\_hns}}}{10}\ (\mu\text{s})$$ | 在每次 `EVENTCALLBACK` 唤醒后查询 `GetCurrentPadding(&pad)` 与 `IAudioClock::GetPosition`，按 `QPC` 商余换算微秒后加上 `pad * 10^6 / f_s` 得到精确 `dac_output_mono_us`；按单周期水位（`1×period`）写入而非满灌 20 ms | 现代 Realtek/USB DAC 从现网 `28–35 ms` 降至 **`10–16 ms`**；若驱动不支持 `IAudioClient3` 则回退 `IAudioClient::Initialize(10 ms)` + `GetStreamLatency` |
| **Linux** (`PipeWire`) | 在 `pw_stream` 的 `process` 回调内调用 `pw_stream_get_time_n(stream, &t, sizeof(t))`（注意 `t.queued` 单位为字节，按帧步幅 $\text{stride} = \text{ch}\cdot\text{sizeof(f32)}$ 折算为帧）：$$L_{\text{hw}} = \left(\frac{t.\text{delay} \cdot t.\text{rate.num}}{t.\text{rate.denom}} + \frac{t.\text{queued}/\text{stride} + t.\text{buffered}}{f_s}\right)\cdot 10^6\ (\mu\text{s})$$ | 将 `t.now`（`CLOCK_MONOTONIC` ns）加上每回调采样的 `(CLOCK_MONOTONIC_RAW - CLOCK_MONOTONIC)` 差值对齐至 M2 时钟轴后叠加 $L_{\text{hw}}$ 作为 `dac_output_mono_us` | PipeWire 默认 quantum `256–512` 帧，`L_hw ≈ 8–16 ms`；BlueZ PipeWire 节点会自动在 `t.delay` 中暴露 A2DP 延迟报告 |
| **HarmonyOS NEXT** (`OHAudio`) | 启动 `OH_AudioRenderer`（低延迟模式 `AUDIOSTREAM_LATENCY_MODE_FAST`），在 `OnWriteData` 回调内调用 `OH_AudioRenderer_GetTimestamp(renderer, CLOCK_MONOTONIC, &framePos, &tsNs)`（自 `ts` 至 `t_now` 期间硬件已继续消费 $t_{\text{now}} - \text{ts}$）：$$L_{\text{hw}} = \frac{N_{\text{submitted}} - \text{framePos}}{f_s}\cdot 10^6 - (t_{\text{now},\mu s} - \text{ts}_{\mu s}) + L_{\text{hal\_const}}\ (\mu\text{s})$$ | 以与 M2 一致的单调时钟为基底，按滑动中位数（5 样本）滤除 `GetTimestamp` 调度抖动后输出 `dac_output_mono_us` | 鸿蒙 PC/平板 Fast 路径 `~12–22 ms`；蓝牙星闪/NearLink 耳机 `~25–45 ms` |

#### 5.4.2 蓝牙 / 外接功放两级声学校准机制

蓝牙耳机/音箱（A2DP/AAC/LDAC 编解码器 + 耳机端 DSP 缓冲）及 HDMI/DP 电视与回音壁往往存在未向操作系统完整上报的 `15–120 ms` 隐藏硬件延迟。M7 提供两级校准闭环：

1. **Level 1 — 持久化手动微调偏置（`userAcousticOffsetMs`）**：
   - 每个物理输出端点按跨重启稳定的 `deviceGlobalId`（`"<hostId>::<platformUid>"`）在配置库与 CRDT 状态中持久化 `userAcousticOffsetMs ∈ [-250.0, +250.0]`（步进 `0.5 ms`，默认 `0.0 ms`）。
   - 控制面同步提供 1 Hz 双端节拍器试听模式（两台设备按当前 $D_{\text{group}}$ 同时发出 10 ms 干脆木鱼脉冲），用户单手拖动滑条即可在 3 秒内凭人耳把“双响”微调成“单一清脆点击”。
2. **Level 2 — 可选一键脉冲声学自动校准（Acoustic Chirp Auto-Calibrator）**：
   - **原理**：利用主机已激活的任意麦克风，由控制面在静谧桌面上依次触发**参考扬声器（$o_{\text{ref}}$）**与**待测扬声器（$o_{\text{target}}$，如蓝牙音箱/显示器）**各发射一段 `20 ms` 对数扫频导频脉冲（Log-Chirp，`1 kHz → 8 kHz`，幅度 `-12 dBFS`，包络带 2 ms 汉宁窗防刺耳，发声时刻精确记录为统一时间轴 $T_{\text{tx}, \text{ref}}$ 与 $T_{\text{tx}, \text{target}}$，两段间隔 `500 ms` 防混响串扰）。
   - **互相关亚样本峰值解算**：Rust 核心在非实时后台线程对麦克风录制缓冲 $m[n]$ 与已知导频模板 $p[n]$ 执行快速频域互相关（GCC-PHAT 广义互相关相位变换，抑制室内早期反射）：
     $$R_{\text{PHAT}}(\tau) = \mathcal{F}^{-1}\!\left(\frac{\mathcal{F}(m)\,\mathcal{F}(p)^*}{\bigl|\mathcal{F}(m)\,\mathcal{F}(p)^*\bigr| + \epsilon}\right), \qquad \hat{\tau}_k = \arg\max_{\tau} R_{\text{PHAT}}(\tau)$$
     通过峰值三点抛物线插值获得亚样本精确到达时刻 $T_{\text{rx}, \text{ref}}$ 与 $T_{\text{rx}, \text{target}}$。
   - **残余偏移更新**：在 `1.5 s` 内自动解算出目标端点相对参考端点的真实未上报空气/蓝牙延迟残差（扣除当前已报硬件延迟差）：
     $$L_{\text{cal}, \text{target}}^{\text{new}} = \bigl[(T_{\text{rx}, \text{target}} - T_{\text{tx}, \text{target}}) - (T_{\text{rx}, \text{ref}} - T_{\text{tx}, \text{ref}})\bigr] - \bigl(\hat{L}_{\text{hw}, \text{target}} - \hat{L}_{\text{hw}, \text{ref}}\bigr) + L_{\text{cal}, \text{ref}}$$
     若互相关信噪比（主峰/次峰比）$\ge 8\text{ dB}$，自动写入 `userAcousticOffsetMs`（精度 **`±0.2 ms`**）；若环境嘈杂置信度不足，安全回绝更新并提示用户静默重试或使用 Level 1 手动微调。

---

### 5.5 三区自适应分段 PI-ASRC（`PiAsrcV2`）与零棘轮缓冲区控制

`crates/midisplay-audio` 以全新的 **`PiAsrcV2`** 彻底替换现网 Swift/C++ `PiAsrcResampler`，同时在消费端根除“早产开闸”与“欠载棘轮”两大架构缺陷。

#### 5.5.1 零棘轮缓冲区控制不变量

1. **严格 PTS 门控开闸（`PrimingUntilPts`）**：
   - 新流启动或 DTX 休眠唤醒时，`PiAsrcV2` 处于 `Priming` 态，严格输出纯净静音零帧且冻结所有控制状态，**直至**：
     - Sync Playout 模式：队首样本满足 $t_{\text{dac\_out}}(n) - L_{\text{hw}} - L_{\text{cal}} \le t_{\text{render\_cb}} + \frac{1}{2}T_{\text{cb}}$（即正好抵达预定发声窗口，而非收到 1~3 样本就盲目开闸）；
     - Solo 模式：环形缓冲水位达到 $L_{\text{buffered}} \ge L_{\text{target\_solo}}$（有线 `8 ms` / Wi-Fi `18 ms`）。
2. **对称欠载与迟到包丢弃（Zero-Ratchet Invariant）**：
   - 当网络突发抖动导致消费端发生真实欠载时，消费端以 2 ms 指数包络平滑淡出防爆音，同时记录**已消费的虚拟全局时间游标** $T_{\text{consumed\_pts}}$（每次欠载继续严格按物理时钟推进 `frame_count / 48000`）。
   - 当迟到的网络包最终抵达时，解包线程在入队 `MdSpscAudioRing` 前执行硬检查：凡 $T_{\text{acoustic}}(n) + 5\text{ ms} < T_{\text{consumed\_pts}}$ 的过期历史帧**直接丢弃并计入 `late_drops` 遥测，严禁压入环形缓冲**！彻底斩断“欠载造帧 + 迟到全收”的单向延迟棘轮。
3. **动态水位联动**：废弃断联的 `setSourceTargetLevelMs`；在 Sync Playout 模式下，重采样器直接以**统一时间轴相位误差 $\Delta e$**（而非死锁的 `10 ms` 缓冲水位）作为唯一控制输入；在 Solo 模式下，动态水位由同一 `midisplay-audio` 实例内 JitterBuffer 实时直传（每 5 ms 原子更新 `AtomicU32`）。

#### 5.5.2 三区自适应分段控制律（Three-Zone Control Law）

设当前滤波后的相位误差为 $\Delta e[k]$（单位：`ms`，$\Delta e > 0$ 表示当前播放滞后于全局目标时间轴 / 队列偏满，需要加速 $r > 1.0$；$\Delta e < 0$ 表示播放超前 / 队列偏空，需要减速 $r < 1.0$），时间步长 $\Delta t = N_{\text{cb}} / f_s$。`PiAsrcV2` 按 $|\Delta e[k]|$ 划分三个互斥且边界带滞回（`±0.4 ms` 防边界抖振）的控制区：

| 控制区域 | 误差区间 $|\Delta e|$ | 控制律与核心参数 | 速率限幅 $\Delta r_{\max}$ | 压摆率 $a_{\text{slew}}$ | 声学听感与收敛性能 |
|---|---|---|---|---|---|
| **Zone A**（稳态微调锁相区） | $|\Delta e| \le 3.0\text{ ms}$ | 经典 PI + 反积分饱和：$u_A = K_p \Delta e + K_i \sum \Delta e \cdot 5\Delta t$<br>$K_p = 4.0\times 10^{-5}\text{ ms}^{-1}$，$K_i = 8.0\times 10^{-7}$ | **`±500 ppm`**（`±0.05%`） | **`100 ppm/s`** | 音高变化 `< 0.87 cents`（完全不可察），精准吸收两机 `±100 ppm` 晶振频偏，稳态误差 **`< ±0.25 ms`** |
| **Zone B**（快速无感追赶区） | $3.0 < |\Delta e| \le 25.0\text{ ms}$ | 高增益比例 + 以 Zone A 入口为终点的连续刹车包络（零过冲、零压摆跳变）：<br>$u_B = \operatorname{sgn}(\Delta e)\min\!\Bigl(3500\text{ ppm},\; K_{p,\text{fast}}|\Delta e| + u_{\text{ff}},\; 500\text{ ppm} + \sqrt{2\,a_{\text{slew}}\,\max(0, |\Delta e| - 2.6)}\Bigr)$<br>$K_{p,\text{fast}} = 1.8\times 10^{-4}\text{ ms}^{-1}$，$u_{\text{ff}} = 1500\text{ ppm}$ | **`±3500 ppm`**（`±0.35%`） | **`1200 ppm/s`** | 音高变化 **`±0.06` 半音（`±6.05 cents`）**，低于常规音乐人耳察觉阈；**20 ms 突发误差 `≈ 6~7 s` 平滑压入 Zone A（比现网 `60–75 s` 快 10 倍以上且零过冲）** |
| **Zone C**（硬跳变交叉淡化重置区） | $|\Delta e| > 25.0\text{ ms}$ | 拒绝漫长变速拖尾；立即在 RingBuffer 内重锚定读指针至目标 PTS，并执行 **5 ms（240 帧）等功率余弦交叉淡化（Phase-Snap Crossfade）**，同时清零 PI 积分器 $I \leftarrow 0$、重置 $r \leftarrow 1.0$ | 瞬时重锚 | N/A | **1 个音频周期（5–10 ms）内瞬间重锁 PTS**，等功率淡化杜绝爆音，彻底消灭百毫秒级延迟滞留 |

> **Zone B 零过冲刹车包络工程说明**：当速率从满载 `3500 ppm`（`3.5 ms/s`）以 $a_{\text{slew}} = 1200\text{ ppm/s}$（`1.2 ms/s²`）减速至 Zone A 上限 `500 ppm`（`0.5 ms/s`）时，精确物理刹车距离为 $d_{\text{brake}} = \frac{3.5^2 - 0.5^2}{2\times 1.2} = 5.00\text{ ms}$。以 Zone A 滞回入口 $|\Delta e| = 2.6\text{ ms}$、终端速率 `500 ppm` 构造刹车上界 $500\text{ ppm} + \sqrt{2\,a_{\text{slew}}\,\max(0, |\Delta e| - 2.6)}$ 后，速率在 $|\Delta e| \le 7.6\text{ ms}$ 时开始平滑退坡，抵达 `2.6 ms` 切入 Zone A 瞬间速率**连续收敛于 `500 ppm`（零截断阶跃）**，彻底规避现网 `PiAsrcResampler` 过冲 `-26 ms` 引发二次欠载的致命震荡。

以下为 `crates/midisplay-audio` 内核 `PiAsrcV2` 的零堆分配、确定性三区步进控制器参考实现（直接用于 RT 线程与 `midisplay-sim` 仿真单测）：

```rust
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AsrcZone { ZoneA, ZoneB, ZoneCPhaseSnap }

pub enum AsrcControlAction {
    /// 保持连续重采样，使用更新后的步长比 `ratio`（1.0 ± 0.0035）
    Resample { ratio: f64, zone: AsrcZone },
    /// 触发 Zone C：要求调用方在 RingBuffer 中重锚读指针并执行 5ms (240帧) 等功率交叉淡化
    TriggerPhaseSnapCrossfade { target_shift_frames: i32 },
}

pub struct PiAsrcV2Controller {
    pub ema_err_ms: f64,
    pub integral: f64,
    pub current_ratio: f64, // 1.0 + ppm * 1e-6
    pub active_zone: AsrcZone,
    pub ema_initialized: bool,
}

impl PiAsrcV2Controller {
    pub const ZONE_A_EXIT_MS: f64 = 3.0;
    pub const ZONE_A_ENTER_MS: f64 = 2.6; // 0.4ms 滞回防边界抖振
    pub const ZONE_C_SNAP_MS: f64 = 25.0;

    #[inline]
    pub fn step_control(
        &mut self,
        instant_err_ms: f64,
        dt_sec: f64,
        freeze_integrator: bool,
        sample_rate_hz: f64,
    ) -> AsrcControlAction {
        let dt = dt_sec.max(1e-4);
        // Zone C 硬跳变判定使用未经慢速平滑的瞬时误差，确保 1 个回调周期即刻响应
        if instant_err_ms.abs() > Self::ZONE_C_SNAP_MS && !freeze_integrator {
            self.ema_err_ms = 0.0;
            self.integral = 0.0;
            self.current_ratio = 1.0;
            self.active_zone = AsrcZone::ZoneA;
            let shift = (instant_err_ms * 1e-3 * sample_rate_hz).round() as i32;
            return AsrcControlAction::TriggerPhaseSnapCrossfade { target_shift_frames: shift };
        }

        // Zone A 用 0.4s 轻平滑抑噪，Zone B 用 0.1s 快跟踪
        let tau = if self.active_zone == AsrcZone::ZoneA { 0.4 } else { 0.1 };
        if !self.ema_initialized {
            self.ema_err_ms = instant_err_ms;
            self.ema_initialized = true;
        } else {
            let alpha = 1.0 - (-dt / tau).exp();
            self.ema_err_ms += alpha * (instant_err_ms - self.ema_err_ms);
        }
        if freeze_integrator {
            return AsrcControlAction::Resample { ratio: self.current_ratio, zone: self.active_zone };
        }

        let abs_e = self.ema_err_ms.abs();
        self.active_zone = match self.active_zone {
            AsrcZone::ZoneA if abs_e > Self::ZONE_A_EXIT_MS => AsrcZone::ZoneB,
            AsrcZone::ZoneB if abs_e < Self::ZONE_A_ENTER_MS => AsrcZone::ZoneA,
            other => other,
        };

        let (target_delta, max_dev, slew_per_sec) = match self.active_zone {
            AsrcZone::ZoneA => {
                const KP: f64 = 4.0e-5;
                const KI: f64 = 8.0e-7;
                const MAX_DEV: f64 = 500.0e-6;
                let max_i = MAX_DEV / KI;
                self.integral = (self.integral + self.ema_err_ms * (dt * 5.0)).clamp(-max_i, max_i);
                ((KP * self.ema_err_ms + KI * self.integral).clamp(-MAX_DEV, MAX_DEV), MAX_DEV, 100.0e-6)
            }
            AsrcZone::ZoneB | AsrcZone::ZoneCPhaseSnap => {
                const KP_FAST: f64 = 1.8e-4;
                const FF_BIAS: f64 = 1500.0e-6;
                const MAX_DEV: f64 = 3500.0e-6;
                const SLEW: f64 = 1200.0e-6;
                // 刹车包络以 Zone A 入口 (2.6ms, 500ppm) 为终点，保证切区瞬间速率连续零跳变
                let rem_e = (abs_e - Self::ZONE_A_ENTER_MS).max(0.0);
                let brake_delta = 500.0e-6 + (2.0 * (SLEW * 1e3) * rem_e).sqrt() * 1e-3;
                let mag = (KP_FAST * abs_e + FF_BIAS).min(MAX_DEV).min(brake_delta);
                (mag.copysign(self.ema_err_ms), MAX_DEV, SLEW)
            }
        };

        let target_ratio = 1.0 + target_delta;
        let max_step = slew_per_sec * dt;
        let step = (target_ratio - self.current_ratio).clamp(-max_step, max_step);
        self.current_ratio = (self.current_ratio + step).clamp(1.0 - max_dev, 1.0 + max_dev);
        AsrcControlAction::Resample { ratio: self.current_ratio, zone: self.active_zone }
    }
}
```

#### 5.5.3 重采样插值核选型：4 点三次 Hermite vs 16 相位窗函数 Sinc

| 指标 | 4 点三次 Hermite（默认推荐，低延迟档） | 16 相位 8-tap Blackman-Harris Sinc（发烧/高保真档） |
|---|---|---|
| 群延迟（Group Delay） | `1.5` 样本（**`0.031 ms`** @ 48 kHz） | `4.0` 样本（`0.083 ms` @ 48 kHz） |
| 20 kHz 通带滚降 / 混叠抑制 | `-1.8 dB` @ 18 kHz / 阻带 `-58 dB` | `-0.08 dB` @ 20 kHz / 阻带 **`-92 dB`** |
| 单立体声 240 帧（5 ms）CPU 开销 | `~1.8 µs`（Apple M / x86_64 AVX2 自动向量化） | `~5.4 µs`（SIMD FMA，占 5 ms 周期 `< 0.11%`） |
| 系数表只读内存（`.rodata`） | `0 B` | `16 × 8 × 4 B = 512 B`（单次常驻 L1d Cache） |
| 相位累加器精度 | `f64`（防连续运行 7×24h `f32` 相位漂移） | `f64`（同左，查表索引 + 线性相位间插值） |

默认档位采用 **4 点三次 Hermite** 保证最小群延迟与极低功耗（`< 0.04%` CPU）；支持通过运行时配置无缝切换 **16 相位 8-tap 窗函数 Sinc**，二者共享完全一致的 `f64` 相位累加器与无堆分配 RT 接口。

---

### 5.6 实时线程绝对安全约束与无锁 SPSC 数据面设计

CoreAudio `IOProc`、WASAPI `MMCSS Pro Audio`、PipeWire RT 线程与 OHAudio 回调均运行在操作系统最高实时调度优先级下；一次 `200 µs` 的优先级反转或页错误就足以导致整帧爆音。因此 `crates/midisplay-audio` 的热路径函数（`md_audio_push_sys_capture_f32`、`md_audio_push_mic_capture_f32`、`md_audio_render_mix_f32`）强制遵守 **RT Audio Callback 五条铁律**：

1. **零阻塞锁（`0 mutex / rwlock / condvar`）**：严禁在回调内获取任何互斥锁、读写锁或自旋等待；控制面下发增益、静音、路由或目标延迟仅通过 `AtomicU32` / `AtomicU64` + `Ordering::Release`/`Acquire` 传递，RT 线程永不阻塞。
2. **零动态堆分配（`0 heap alloc / Box / Vec / String`）**：所有环形缓冲、重采样历史状态、混音临时缓冲（`mix_scratch`、`slot_scratch`、`aec_ref_scratch`）必须在流创建时一次性静态/槽位预分配，RT 路径仅操作 `&mut [f32]` 裸切片。
3. **零系统调用与日志 I/O（`0 syscall / logging / clock lock`）**：严禁在回调内打印日志、写文件、发 socket 或动态查询 OS 属性；遥测指标（欠载次数、峰值电平、相位误差微秒数）仅递增/写入 `Relaxed` 原子计数器，由低优先级诊断线程定时轮询读取。
4. **零 FFI 动态回调派发（`0 dynamic callback / trait object unwind`）**：热路径 C ABI 直接接受预注册的裸指针句柄（`const MdAudioCaptureRing*` / `const MdAudioRenderContext*`），不反向回调 Swift/C++/ArkTS 闭包，且经由内联非 panic 路径执行（避免 `catch_unwind` 以外的任何栈展开开销）。
5. **非正规浮点清零防护（Denormal FTZ/DAZ Flush）**：在每次 RT 混音/滤波器入口对极小衰减尾音施加防非正规数钳位（或在硬件侧设置 `x86_64` MXCSR `FTZ|DAZ` / `aarch64` `FPCR.FZ` 并在函数退出时恢复，同时对 `|x| < 1e-20` 样本清零），防止 IIR/软削波/淡出尾音触发 CPU 100× 性能悬崖。

#### 5.6.1 缓存行隔离 `MdSpscAudioRing` 与时间戳锚点槽 Rust 内存布局

为消除跨核伪共享（False Sharing）并在不增加逐样本内存膨胀的前提下将精确采集/同步时间戳无锁传递给消费者，M7 定义如下 `#[repr(C, align(64))]` 跨 FFI 共享内存结构（每 240 帧音频槽自动关联一条环形时间戳锚点）：

```rust
use core::sync::atomic::{AtomicU32, AtomicU64, Ordering};

/// 单条时间戳锚点：记录某写入游标位置对应的精确单调/统一时刻与同步组预算。
/// 大小严格为 32 字节（2 条锚点占满 1 条 64B Cache Line）。
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct TimestampedRingAnchor {
    /// 该锚点对应的环形缓冲区单调递增帧游标（写入帧首位置）
    pub frame_cursor: u64,
    /// 统一时钟域采集时刻 T_cap_unified (us)，Solo/未同步时为本地单调 us
    pub unified_capture_ts_us: i64,
    /// 本帧归属的同步组总延迟预算 D_group (us)；0 表示 Solo 极低延迟模式
    pub group_playout_delay_us: u32,
    /// 高 16 位 sync_epoch | 中 8 位 sync_flags | 低 8 位 clock_epoch_low8
    pub sync_epoch_and_flags: u32,
    /// 采集端/接收端写入时刻本地单调 us（用于本地延迟线与诊断排障）
    pub local_ingest_mono_us: i64,
}

/// 缓存行对齐的无锁单生产者单消费者（SPSC）音频环形缓冲头。
/// 读写游标严格分占独立 64B Cache Line，彻底消除多核 MESI 缓存行乒乓。
#[repr(C, align(64))]
pub struct MdSpscAudioRing {
    // --- Cache Line 0: 只读元数据（创建后永不修改） ---
    pub capacity_frames: u32,        // 必为 2 的幂（默认 16384 帧 = 341.3 ms @ 48 kHz）
    pub frame_mask: u32,             // capacity_frames - 1
    pub channels: u32,               // 1 (单声道麦/AEC) 或 2 (立体声交织 L,R)
    pub sample_rate_hz: u32,         // 固定 48000
    pub anchor_capacity: u32,        // 必为 2 的幂（默认 128 槽，覆盖 > 640 ms）
    pub anchor_mask: u32,            // anchor_capacity - 1
    pub samples_ptr: *mut f32,       // 预分配 capacity_frames * channels 个 f32
    pub anchors_ptr: *mut TimestampedRingAnchor, // 预分配 anchor_capacity 个锚点
    pub _pad_meta: [u8; 24],

    // --- Cache Line 1: 生产者独占写（Producer-Owned Write Cursors） ---
    pub write_frame_cursor: AtomicU64,
    pub write_anchor_cursor: AtomicU64,
    pub producer_overrun_drops: AtomicU64,
    pub producer_late_drops: AtomicU64,
    pub _pad_prod: [u8; 32],

    // --- Cache Line 2: 消费者独占写（Consumer-Owned Read Cursors） ---
    pub read_frame_cursor: AtomicU64,
    pub read_anchor_cursor: AtomicU64,
    pub consumer_underruns: AtomicU64,
    pub last_phase_error_us: AtomicU32, // i32 bitcast，供诊断线程零锁采样
    pub _pad_cons: [u8; 36],
}

// SAFETY: MdSpscAudioRing 严格遵循单生产者单消费者（SPSC）不变式：
// 生产者仅写 [write_frame_cursor, read_frame_cursor + capacity) 空闲区并通过 Release 发布游标；
// 消费者经 Acquire 读取游标后仅读已提交区，双方无重叠写且游标分占独立 64B 缓存行。
unsafe impl Send for MdSpscAudioRing {}
unsafe impl Sync for MdSpscAudioRing {}

impl MdSpscAudioRing {
    /// RT-safe 生产者写入一帧音频并原子挂接时间戳锚点（零锁、零分配、零数据竞争）。
    /// # Safety
    /// 仅允许唯一生产者线程调用，且 `interleaved` 指向至少 `frames * self.channels` 个有效 `f32`。
    #[inline]
    pub unsafe fn push_interleaved_with_anchor(
        &self,
        interleaved: *const f32,
        frames: u32,
        anchor: TimestampedRingAnchor,
    ) -> u32 {
        let w = self.write_frame_cursor.load(Ordering::Relaxed);
        let r = self.read_frame_cursor.load(Ordering::Acquire);
        let used = w.wrapping_sub(r) as u32;
        let free = self.capacity_frames.saturating_sub(used);
        if frames == 0 || free < frames {
            self.producer_overrun_drops.fetch_add(1, Ordering::Relaxed);
            return 0;
        }
        let ch = self.channels as usize;
        let start = (w as u32 & self.frame_mask) as usize;
        let first_part = (self.capacity_frames as usize - start).min(frames as usize);
        // SAFETY: free >= frames 保证该区间尚未被消费者读取，生产者独占写入无竞争。
        core::ptr::copy_nonoverlapping(
            interleaved,
            self.samples_ptr.add(start * ch),
            first_part * ch,
        );
        let remain = frames as usize - first_part;
        if remain > 0 {
            core::ptr::copy_nonoverlapping(
                interleaved.add(first_part * ch),
                self.samples_ptr,
                remain * ch,
            );
        }
        // 写入对应时间戳锚点：严格检查锚点空闲槽位，绝不覆盖消费者尚未读取的非原子槽（防 UB）
        let aw = self.write_anchor_cursor.load(Ordering::Relaxed);
        let ar = self.read_anchor_cursor.load(Ordering::Acquire);
        if aw.wrapping_sub(ar) < self.anchor_capacity as u64 {
            let mut tagged = anchor;
            tagged.frame_cursor = w;
            // SAFETY: aw - ar < anchor_capacity 保证该锚点槽空闲，与消费者读取严格互斥。
            *self.anchors_ptr.add((aw as u32 & self.anchor_mask) as usize) = tagged;
            self.write_anchor_cursor.store(aw.wrapping_add(1), Ordering::Release);
        }
        // 若锚点槽瞬时已满（如极小 64 帧碎包高频推送），跳过本次锚点写入，消费者按上一有效锚点与帧游标差值精确线性外推。
        // Release 栅栏保证样本与锚点对消费者全量可见
        self.write_frame_cursor.store(w.wrapping_add(frames as u64), Ordering::Release);
        frames
    }
}
```

- **容量与零棘轮保障**：每个播放槽 `MdSpscAudioRing` 默认分配 `16384` 帧（`341.3 ms` @ 48 kHz，单槽立体声占用 `128 KiB`，足以容纳 220 ms 蓝牙同步组快端延迟线 + 120 ms 瞬态余量），并在入队前执行 `T_acoustic` 过期检查与 `Zone C` 读指针重锚定，彻底杜绝延迟膨胀。
- **跨 C ABI 热路径渲染管线契约**：`midisplay-ffi-c` 暴露的 `md_audio_render_mix_f32(ctx, endpoint_slot, out_interleaved_lr, frames, dac_output_mono_us) -> MdRenderResult` 直接驱动单输出端点的全套无锁混音链路，固定按以下 6 步零分配顺序执行（所有中间缓冲均预分配于 `MdAudioRenderContext` 内）：
  1. **FTZ/DAZ 防护入口**：刷新硬件非正规数标志并清零 `mix_scratch[0..frames*2]`；
  2. **遍历最多 8 路音源槽位**（槽 0 专供本机 `LocalSyncDelayLine`，槽 1..7 供远端主机）：原子读取槽位 `active`、`target_digital_gain` 与 `reset_epoch`；
  3. **锚点相位解算与 `PiAsrcV2` 消费**：结合入参 `dac_output_mono_us` 与队首 `TimestampedRingAnchor` 计算精确相位误差 $\Delta e$，执行 `PrimingUntilPts` 门控或三区重采样/5ms 交叉淡化写入 `slot_scratch`；
  4. **无咔嗒声增益渐变与总线叠加**：调用 `LinearGainRamp`（5 ms = 240 帧逐样本线性斜坡，与 `AUDIO_MIXER_SPEC.md` §3.2 严格一致）后将 `slot_scratch` 累加至 `mix_scratch`；
  5. **末端 `SoftKneeLimiter` 防削波**：对 `mix_scratch` 原地执行 $T = 0.891 / C = 0.989$ 软限幅并拷贝至宿主输出缓冲 `out_interleaved_lr`（若单声道输出则执行 `0.5 * (L + R)` 缩混）；
  6. **外放 AEC3 参考镜像**：若该端点 `is_loudspeaker == true` 且全网存在活跃麦克风，同步将已对齐声学时刻的 `0.5 * (L + R)` 写入该端点的无锁 `aec_ref_ring`（`MdRenderResult` 返回实际渲染帧数、是否欠载及瞬时峰值供宿主电平表零锁读取）。

---

### 5.7 $M \times N$ 分布式路由矩阵、`third_party/webrtc_aec3` 统一封装与 PCM16/Opus 编码

#### 5.7.1 承接 `AUDIO_MIXER_SPEC.md` 的四大核心混音不变量

`crates/midisplay-audio` 成为跨四端分布式音频状态机的唯一真相来源（Single Source of Truth），完整继承并形式化锁定既有规格的四条红线：

1. **Per-Entity Lamport LWW CRDT（无全局整包覆盖冲突）**：
   - 每个独立控制实体（全局激活麦 `activeMicGlobalId`、单个麦克风音量/静音、单个主机收音接收开关、单个主机音源音量/静音、单个输出设备音量/静音/声学偏置、单个路由边 `Route(H_i -> O_j)`）均携带独立 `EntityVersionStamp { lamport_seq: u64, writer_host_id: PeerHostId }`。
   - 合并规则严格按全序 `(lamport_seq, writer_host_id)` 取大值；任意 $N$ 台节点并发拖动不同瓷片互不覆盖，消息乱序到达下满足交换律、结合律与幂等律，100% 最终强收敛。
2. **级联音量与硬件/数字增益防平方衰减不变量（`EffectiveGain`）**：
   - 逻辑声学目标增益严格满足：
     $$\text{EffectiveGain}(H_i \to O_j) = \mathbb{I}(\neg\text{muted}(H_i)) \cdot \mathbb{I}(\neg\text{muted}(O_j)) \cdot \frac{\text{Vol}(H_i)}{100} \cdot \frac{\text{Vol}(O_j)}{100}$$
   - 硬件增益分离铁律：当输出端点 $O_j$ 具备硬件音量控制（`.osEndpointHardware` / `.smartMonitorBleAdb` / `.ddcHardwareVcp62`）时，仅由控制面将 $\text{Vol}(O_j)$ 写入硬件，混音总线仅乘以**音源数字增益** $\frac{\text{Vol}(H_i)}{100}$（严禁重复乘以 $\frac{\text{Vol}(O_j)}{100}$ 导致二次方衰减）；仅当 $O_j$ 为 `.pureSoftwareDigital` 时才在混音总线内乘以二者之积。音量跳变经 `5 ms`（240 帧）逐样本线性渐变 `LinearGainRamp` 平滑过渡。
3. **零延迟软削波包络限幅器（`SoftKneeLimiter`）**：
   - 多路音源在输出总线线性叠加后，末端串接与现网完全等价的 `SoftKneeLimiter`：阈值 $T = 0.891$（`-1.0 dBFS`，低于 $T$ 保持 `1.0` 严格恒等直通零失真）、天花板 $C = 0.989$（`-0.1 dBFS`）、$\tau_{\text{atk}} = 0.5\text{ ms}$、$\tau_{\text{rel}} = 50.0\text{ ms}$；越限样本经平滑 $C^\infty$ 曲线 $y = \operatorname{sgn}(s)\!\left[T + (C - T)\tanh\!\left(\frac{|s| - T}{C - T}\right)\right]$ 压缩，严格保证输出位于 $[-0.989, +0.989]$。
4. **耳机摘下/断连 `< 5 ms` 防社死硬熔断 + DTX `-65 dBFS` 静音停发**：
   - 当任一 `isPersonalHeadphoneOutput == true` 端点触发硬件离线/摘下事件，内核在 `< 5 ms` 内原子将其置为 `muted = true, is_suspended_by_disconnect = true`，绝不将跨机/本机流自动漂移至处于 `muted == true` 的内置扬声器；若原处于 `DirectHardwareBypass`，同步强制静音 OS 默认内置扬声器并向 UI 快照发出安全挂起通知。
   - **DTX 连续静音停发**：音源连续 `100` 帧（`500 ms`）峰值 $\le -65\text{ dBFS}$ 时，发送 3 帧余弦淡出尾包后转入 `DTX_SILENCE`，仅每 `1000 ms` 发送 1 帧 40B 空载荷 `MDA2` 心跳保活（`D = 1`），空闲带宽趋近 `0`；突发唤醒启用 `2 ms`（96 帧）预卷与余弦淡入保护起音瞬态。

#### 5.7.2 `third_party/webrtc_aec3` 四端静态复用与 Sync Playout 远端外放参考对齐

仓库现有的 `third_party/webrtc_aec3/src/midisplay_aec3.cc`（851 行自包含零外部依赖 C++17 实现，32 分区频域自适应滤波 + 残余回声抑制 + 500 ms 最大延迟覆盖）与 C 接口 `third_party/webrtc_aec3/include/midisplay_aec3.h`（`md_aec3_create/destroy/reset/set_stream_delay_ms/analyze_render/process_capture/get_metrics`）质量成熟，**无需重写为 Rust**，由 `crates/midisplay-audio/build.rs` 受 Cargo feature **`bundled-aec3`** 门控统一编译打包进 `libmidisplay_core.a` / `midisplay_core.lib`（Phase 0 冒烟期默认关闭 `bundled-aec3` 以避免与现网宿主已链接的 `midisplay_aec3` 产生双副本 ODR 符号冲突；Phase 1 W3 切换音频适配器时原子开启 `bundled-aec3` 并同步移除 macOS `-lmidisplay_aec3_${arch}` 与 `MonitorSwitch.vcxproj` 的 `<ClCompile Include="..\third_party\webrtc_aec3\src\midisplay_aec3.cc" />`）：

- **四端 `build.rs` 工具链兼容矩阵**：
  - **macOS (`aarch64-apple-darwin` / `x86_64-apple-darwin`)**：`-std=c++17 -O3 -fno-exceptions -fno-rtti`，静态归档进 `libmidisplay_core.a`，`build.sh` 仅链接 `-lc++`，在 Phase 1 W3 彻底取代 `build/aec3/libmidisplay_aec3_${arch}.a` 胶水脚本，100% 保持纯 `swiftc` 直编与 `$0` `subject.OU` 稳定签名（零 `cdhash`）。
  - **Windows (`x86_64-pc-windows-msvc` / `aarch64-pc-windows-msvc`)**：`/std:c++17 /O2 /MD /EHs-c- /D_HAS_EXCEPTIONS=0 /GR-`（注意 MSVC 必须写 `/EHs-c-` 彻底关闭异常以对齐 `-fno-exceptions`，并严格匹配 `MonitorSwitch.vcxproj` 动态 CRT `/MD` `MultiThreadedDLL`，零新增外部 DLL）。
  - **Linux (`x86_64/aarch64-unknown-linux-gnu`)**：`-std=c++17 -O3 -fPIC -fno-exceptions -fno-rtti`。
  - **HarmonyOS NEXT (`aarch64/x86_64-unknown-linux-ohos`)**：自动探测 `OHOS_NDK_HOME` 的 `clang++` 与 `--target=aarch64-linux-ohos` sysroot，纯标准 C++17 零 POSIX 缺失依赖直编。

```rust
// crates/midisplay-audio/build.rs — 受 `bundled-aec3` 门控四端静态封装 third_party/webrtc_aec3
fn main() {
    if std::env::var_os("CARGO_FEATURE_BUNDLED_AEC3").is_none() {
        return; // Phase 0 冒烟期关闭，防止与宿主既有 midisplay_aec3 发生 ODR 符号重复
    }
    let manifest_dir = std::path::PathBuf::from(std::env::var("CARGO_MANIFEST_DIR").unwrap());
    let aec3_root = manifest_dir.join("../../../third_party/webrtc_aec3");
    let src = aec3_root.join("src/midisplay_aec3.cc");
    let inc = aec3_root.join("include");
    println!("cargo:rerun-if-changed={}", src.display());
    println!("cargo:rerun-if-changed={}", inc.join("midisplay_aec3.h").display());

    let target = std::env::var("TARGET").unwrap();
    let mut build = cc::Build::new();
    build.cpp(true).file(&src).include(&inc);

    if target.contains("windows-msvc") {
        // 严守与 MonitorSwitch.vcxproj 一致的动态 CRT (/MD) 且用 /EHs-c- 关闭 C++ 异常
        build.flag("/std:c++17").flag("/O2").flag("/MD")
             .flag("/EHs-c-").define("_HAS_EXCEPTIONS", "0").flag("/GR-");
    } else {
        build.flag("-std=c++17").flag("-O3").flag("-fno-exceptions").flag("-fno-rtti");
        if target.contains("linux-gnu") || target.contains("linux-ohos") {
            build.flag("-fPIC");
        }
    }
    build.compile("midisplay_aec3");
}
```

- **Sync Playout 场景下的 AEC3 参考流精确对齐（解决多端同播回声消除失效问题）**：
  - 现网 `AudioMixerCoordinator.swift:L3306-L3330` 在开启跨机外放时将远端参考流直接按“采集/收包时刻”喂入 `aecEngine`，与物理扬声器实际出声时刻相差 `40–180 ms`。
  - M7 规定：所有非耳机外放（`isLoudspeakerOutput == true`）的混音参考流，无论音源来自本机还是远端，**统一经由与物理扬声器相同的 `T_acoustic(n)` 声学呈现时刻对齐后再以单声道 10 ms（480 样本）步长喂入 `md_aec3_analyze_render`**，并将本机麦克风采集延迟 $L_{\text{mic\_cap}}$ 与参考渲染余量之和精确写入 `md_aec3_set_stream_delay_ms`，使 AEC3 `RenderDelayBuffer` 始终锁定在最优线性收敛窗内（ERLE $\ge 18\text{ dB}$）。
  - **内存预算铁律**：严格保留懒初始化与 **30 秒空闲自动销毁**策略（`idle_release_secs = 30.0`，无激活麦克风或无非耳机外放持续 30 s 即调用 `md_aec3_destroy` 释放约 **`1.4 MiB`** 频域状态内存），严守 Windows 托盘 `< 15 MiB` 驻留红线。

#### 5.7.3 双编码分阶段演进（Phase 1 无损 `PCM16LE` + Phase 1.5 静态 C `libopus` 5ms CELT）与 `MDA2` 40B 线协议

1. **分阶段双编码策略（已固化架构决策）**：
   - **Phase 1 首发明确范围 — 纯无损低延迟档（`Codec = 0: PCM16LE 48kHz`，零 Opus 依赖）**：Phase 1 聚焦根治多设备回声，**不引入任何 Opus 库依赖**（`CAP_AUDIO_CODEC_OPUS` 置 `0`）。用于有线直连、千兆 LAN 及常规 5GHz Wi-Fi：每包封装 **5 ms = 240 立体声帧 = `960 B` 载荷** + `40 B` `MDA2` 帧头 = **`1000 B < 1280 B`（IPv6 最小安全 MTU，0 IP 分片）**；**编码算法延迟严格 `0 ms`**，单路带宽 `1.60 Mbps`（含协议头）。
   - **Phase 1.5 增强排期 — 静态 C `libopus` 抗抖动/跨子网回退档（`Codec = 1: Opus 48kHz 5ms CELT`）**：明确排入 **Phase 1.5**，通过 `crates/midisplay-audio/build.rs`（Cargo feature `bundled-opus`）使用 `cc` 编译随仓裁剪版静态 C `libopus`（BSD-3-Clause，仅保留 CELT 定点/浮点核，裁除未使用的 SILK 编码器，零外部动态库，100% 兼容 MSVC `/MD` 与 `aarch64-unknown-linux-ohos`）。当双端均开启 `CAP_AUDIO_CODEC_OPUS`（Bit 8），且接收端反馈连续 3 秒丢包率 `> 2%` 或 RFC 3550 抖动 `> 12 ms` 时，音源端在帧边界无缝切换至 `OPUS_APPLICATION_RESTRICTED_LOWDELAY` 5 ms CELT 帧（`64–96 kbps`，单帧 `~100–120 B`）。由于 Opus 5 ms 帧运行于纯 CELT 模式（SILK LBRR 带内 FEC 仅支持 `>= 10 ms` 帧），M7 采用**包级前帧冗余（Packet-Level Redundancy）**：置位 `SyncFlags.REDUNDANT_PREV (0x04)` 并在同一 UDP 载荷末尾附带上一帧的紧凑 Opus 包（`[u16 cur_len][cur_opus][prev_opus]`，总载荷仅 `~200–260 B`，带宽仍较 PCM16LE 下降 `> 73%` 且可 **100% 比特级无损恢复任意单包丢失**；编码算法延迟仅 `2.5 ms`，自动计入 $L_{\text{cap}, m}$ 保持声学零偏移）。网络恢复稳定 `15 s`（丢包 `< 0.5%` 且抖动 `< 6 ms`）后无感切回无损 `PCM16LE`。

2. **`MDA2` 40-Byte Big-Endian 线协议契约**：
   - `MDA2` 的字节级位域布局、方向独立密钥 `media_key_{dir}`、96-bit 唯一 Nonce 构造与 `SyncFlags` 完整标志位表以 **本文 §3.4.3 冻结定义为唯一权威**（不在此处重复定义两套表）。与 `v2` 旧对端通信时（对端未宣告 `CAP_SYNC_PLAYOUT_V3`），自动回退现网 32 B `MDA1`（`HMAC-SHA256-64` 认证）。

#### 5.7.4 `MDA2` 紧凑帧 Golden Hex 测试向量与 Sync Playout 对齐算例

**A. 硬编码 `MDA2` 非静音紧凑帧 Golden Test Vector（所有四端/Rust 编解码单测必须与 §3.5.2 G4 一并逐字节命中）**

- **测试输入参数（严格遵循 §3.4.3 唯一冻结定义，经独立 RFC 8439 实现交叉验证）**：
  - 方向媒体密钥 `media_key_dir`（32 B）：`00 01 02 … 1f`（与 §3.5.2 G3/G4 同一测试密钥）
  - `Magic` = `"MDA2"` (`4d 44 41 32`)；`VerFlagsCodec` = `0x98`（`Ver=0b10 [2], D=0, E=1 [AEAD], Ch=2 [Stereo], Cdc=0 [PCM16LE]`）
  - `StreamKind` = `0x01`（`HostSystemAudio`）；`FrameSamples` = `2`（最小自包含向量：2 立体声帧 = 4 个 `i16` = 8 B 载荷）
  - `SourceHostShortId` = `0x8F14E45F`；`SeqNum` = `420`（`0x000001A4`）
  - `UnifiedCaptureTsUs` = `1_700_000_000_500_000`（`0x00060A241825E120`）
  - `GroupPlayoutDelayUs` = `62_000`（`62.000 ms`，`0x0000F230`）
  - `SyncEpoch` = `3`（`0x0003`），`SyncFlags` = `0x11`（`SYNC_VALID | SYNC_MODE_GROUP`），`ClkEpochLow8` = `0x01`
  - `Nonce`（12 B）：`8f 14 e4 5f 00 03 01 00 00 00 01 a4`；`AAD` = `Header[0..31]`
  - 明文 `Payload`（PCM16LE 交织 `[+16384, -16384, +8192, -8192]`，对应 `f32 [+0.5, -0.5, +0.25, -0.25]`）：`00 40 00 c0 00 20 00 e0`
- **期望输出（完整 48 B 加密报文：`AuthTag64 = 0x30bed46c2c85fb6d`，8 B 密文 = `0e 71 54 c6 56 c4 df e2`）**：

```text
Offset  00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f   Field Breakdown
0x0000: 4d 44 41 32 98 01 00 02 8f 14 e4 5f 00 00 01 a4   "MDA2" | 0x98 | 0x01 | 2 | HostId | Seq=420
0x0010: 00 06 0a 24 18 25 e1 20 00 00 f2 30 00 03 11 01   CaptureTsUs=1.7e15+5e5 | D_group=62ms | Epoch/Flags
0x0020: 30 be d4 6c 2c 85 fb 6d 0e 71 54 c6 56 c4 df e2   AuthTag64 (Poly1305[0..8]) | 8B Encrypted PCM16LE
```

**B. Sync Playout 跨机零回声对齐数值算例**

沿用上述 Golden 帧（$\hat{T}_{\text{cap\_unified}}(420) = 1{,}700{,}000{,}000{,}500{,}000\text{ }\mu\text{s}$，$D_{\text{group}} = 62{,}000\text{ }\mu\text{s}$），假设音源为 MacBook（`H_mac`），经 5GHz Wi-Fi 与本机内置扬声器（`O_mac_spk`）及 Windows 台式机桌面音箱（`O_win_spk`）双端同播：

1. **全网统一声学目标时刻**：$T_{\text{acoustic}}(420) = 1{,}700{,}000{,}000{,}562{,}000\text{ }\mu\text{s}$。
2. **快端（本机 `O_mac_spk`）**：已知本机时钟偏移 `0`，采集后即刻入队（$t_{\text{now,mac}} = \hat{T}_{\text{cap}} + 6{,}000\text{ }\mu\text{s}$），CoreAudio 输出硬件延迟 $L_{\text{hw,mac}} = 12{,}500\text{ }\mu\text{s}$，$L_{\text{cal,mac}} = 0$。则本机 `LocalSyncDelayLine` 精确等待：
   $$\Delta_{\text{hold,mac}} = 62{,}000 - 12{,}500 - 6{,}000 = \mathbf{43{,}500\text{ }\mu\text{s}\;(43.5\text{ ms} = 2088\text{ 帧})}$$
   精确在 `t_now + 43.5 ms` 送入 AUHAL，再经 `12.5 ms` CoreAudio 管线于 $T_{\text{acoustic}}(420)$ 准点出声。
3. **慢端（远端 `O_win_spk`）**：经 5GHz Wi-Fi 传输 `11.0 ms` 到达（到达时距采集已过 `17.0 ms`），M2 `UnifiedToLocal_win` 扣除本地时钟偏移后还原本地目标时刻；WASAPI `IAudioClient3` 实测 $L_{\text{hw,win}} = 14{,}200\text{ }\mu\text{s}$，外接功放声学校准 $L_{\text{cal,win}} = +8{,}800\text{ }\mu\text{s}$（总硬件+功放 `23.0 ms`）。则 Windows 端排队保持时长：
   $$\Delta_{\text{hold,win}} = 62{,}000 - 23{,}000 - 17{,}000 = \mathbf{22{,}000\text{ }\mu\text{s}\;(22.0\text{ ms} = 1056\text{ 帧})}$$
   在 `t_recv + 22.0 ms` 经 `PiAsrcV2` 送入 WASAPI，再经 `23.0 ms` 驱动与功放管线，同样于 $T_{\text{acoustic}}(420) \pm 0.9\text{ ms}$ 准点出声——两台设备的声波在同一毫秒到达用户双耳，**回声彻底归零**。


---

## 6. 多机拓扑、对等 KVM、跨机显示协同、剪贴板与高速文件流（M3 / M4 / M5 / M6）

本章将 MiDisplay 当前在 `macos/Sources/Core/{Peer,Synergy,PortHostSync,OffHostDisconnectPolicy}`（`25,059` 行 Swift）与 `windows/{PeerLayout,LocalSeamWarp,SoftKvm*,Clipboard*,PortHostSync,OffHostDisconnect}`（实测 `30,156` 行 C++20，另含 `WinDragSessionMonitor` / `TransferCapsuleHud` 等配套胶水）中高度镜像的四大协同域统一收口至 `midisplay-display-sync` 与 `midisplay-synergy` 两个纯 Rust Crate，并将全部双机假设（`peerHostId` 单对端）泛化为 **$N \ge 2$ 节点无主从对等模型**。

### 6.1 M3 多节点物理毫米拓扑与接缝引擎（`midisplay-display-sync`）

#### 6.1.1 $N$ 节点统一物理毫米工作区 `UnifiedWorkspaceLayout v3`

在跨平台异构缩放（macOS 逻辑点 `2x` Retina、Windows 物理像素 `100%~250%` DPI、Linux Wayland Fractional Scaling、鸿蒙 VP）并存的桌面环境中，像素坐标在不同 OS 与不同尺寸显示器间不可通约。`midisplay-display-sync` 强制以 **真实物理毫米（mm）坐标系** 作为全网唯一几何基准，将现网双机 `display_workspace.json` 与控制帧 `0x10 topologyHello` / `0x11 sharedLayoutSync` 升级为 `UnifiedWorkspaceLayout v3`（对 `v2` 对端自动降级投影为 2 节点子集）：

```rust
pub struct UnifiedDisplayNode {
    pub host_id: PeerHostId,          // 36 字符小写 UUID newtype（PeerHostId(Uuid36)，见 §3.1.1）
    pub display_key: String,          // 稳定屏键（含 EDID / 连接器指纹）
    pub edid_pnp_id: [u8; 3],         // 3 字母 EDID 厂商码（如 "XMI" / "DEL" / "GSM"）
    pub edid_serial: u32,             // EDID 序列号（用于识别跨机共享物理显示器）
    pub width_mm: f64,                // 旋转后真实物理宽（含 manualDiagonalInches 兜底）
    pub height_mm: f64,               // 旋转后真实物理高
    pub x_mm: f64,                    // 全局工作区左上角 X（mm）
    pub y_mm: f64,                    // 全局工作区左上角 Y（mm）
    pub bounds_os: RectF64,           // 所属宿主机 OS 指针坐标系矩形（macOS pt / Win px）
    pub pixel_size: (u32, u32),       // 物理像素分辨率（用于计算异构 PPI 差值）
    pub rotation_deg: u16,            // 0 | 90 | 180 | 270
    pub anchored_vcp60: Option<u16>,  // 绑定至该主机的 DDC VCP 0x60 端口码或智能源 ID
    pub is_active: bool,              // 软断开或休眠时为 false，自动从活接缝图剔除
}

pub struct UnifiedWorkspaceLayout {
    pub layout_revision: u64,         // Lamport 逻辑版本号，配合 origin_host_id 做 LWW 收敛
    pub origin_host_id: PeerHostId,
    pub updated_at_ms: i64,
    pub nodes: Vec<UnifiedDisplayNode>,
}
```

- **共享物理显示器识别（Shared Physical Monitor Matching）**：当节点 $A$ 与节点 $B$ 上报的非内置显示器满足 `(edid_pnp_id, edid_serial)` 精确匹配（且 `edid_serial != 0`），或同时在 Redmi 智能显示器 `PortHostSync` 端口租约表 `[23, 24, 29, 30]` 中命中同一物理设备时，拓扑求解器将两者标记为同一 `SharedMonitorGroup`：
  1. 在物理毫米画布中合并为同一块物理屏位，避免重复占位导致跨屏几何错位；
  2. 为 M4 跨机 DDC 反向拉回提供「本机锚定端口 ↔ 对端当前活跃端口」双向索引；
  3. 任一主机切走信号源并软断开该屏（`is_active = false`）时，接缝图立即重算，剩余主机之间自动直连缝合。

#### 6.1.2 跨机接缝与同机异构 PPI `LocalSeamWarpEngine` 统一求解

`midisplay-display-sync` 用一套统一的接缝几何求解器同时驱动 **跨机 KVM 接缝穿越** 与 **单机多屏异构 PPI 本地接缝重映射**（替代现网 `macos/Sources/Core/Peer/LocalSeamWarpEngine.swift` 与 `windows/LocalSeamWarp.h`）：

| 接缝几何参数 | 冻结常量值 | 物理与交互语义 |
|---|---:|---|
| 接缝垂直最大间隙 `seam_touch_gap_max_mm` | `15.0 mm` | 两屏平行边间距 $\le 15.0\text{ mm}$ 即视为物理相邻接缝 |
| 接缝平行最小重叠 `seam_min_overlap_mm` | `20.0 mm` | 两屏沿接缝方向的投影重叠长度 $\ge 20.0\text{ mm}$ 才建边 |
| 跨屏入口内缩 `edge_entry_inset_pt` | `6.0 pt` | 跨入对端屏幕时的法向内缩，与 `3.0 pt` 边缘命中容差共同构成 `3.0 pt` 防反弹死区 |
| 同边防反弹冷却 `re_cross_min_dwell_ms` | `28 ms` | 刚跨入同屏同边后的硬驻留防抖窗口 |
| 角落防误触死区 `corner_deadzone_inset_pt` | `12.0 pt` | 当共享接缝长度 $\ge 60.0\text{ pt}$ 时，两端各屏蔽 `12.0 pt` 防止关窗/触发角落热区误跨 |
| 拖拽态外物理边缝迟滞 `drag_outer_threshold_pt` | `14.0 pt` (`150 ms` 窗) | 拖拽窗口贴边（容差 `0.5 pt`）时须持续外推累积 `14.0 pt` 才跨屏，杜绝贴边分屏误跨 |
| 拖拽态夹心内接缝阈值 `drag_inner_threshold_pt` | `6.0 pt` | 跨机夹心内缝拖拽穿越门限 |
| 同机异构 PPI 推荐开启阈值 | `> 5.0%` | 本机相邻双屏有效 PPI 相对差 $\frac{|\text{PPI}_A - \text{PPI}_B|}{\max(\text{PPI}_A,\text{PPI}_B)} > 0.05$ 时自动推荐开启 |
| 本地接缝重映射冷却与滞回 | `100 ms` / `12.0 px` | `LocalSeamWarpEngine` 重映射后防回弹冷却 `100 ms`、反向滞回 `12.0 px`、入口内缩 `1.0 px` |

物理毫米等比映射公式：若指针在源屏 $S$ 上沿接缝轴的归一化物理位置为 $u = \frac{p_\parallel - S_{\text{start}}}{S_{\text{span}}} \in [0,1]$，先换算为全局物理坐标 $y_{\text{mm}} = S_{y,\text{mm}} + u \cdot S_{h,\text{mm}}$，再钳位至共享重叠区间 $[O_{\min,\text{mm}}, O_{\max,\text{mm}}]$ 并逆映射回目标屏 $T$ 的 OS 指针坐标：
$$p'_{\parallel} = T_{\text{bounds,start}} + \frac{\operatorname{clamp}(y_{\text{mm}}, O_{\min,\text{mm}}, O_{\max,\text{mm}}) - T_{y,\text{mm}}}{T_{h,\text{mm}}} \cdot T_{\text{bounds,span}}$$
确保从 27 英寸 4K 屏跨向 14 英寸笔记本屏（同机或跨机）时，指针与窗口拖拽轨迹在物理桌面空间中保持 **零阶跃直线连续**。

#### 6.1.3 窄带单色边缘辉光评估器与 `0x14 / 0x15` 光学标尺校准

- **单色极简边缘辉光评估器（Edge Portal Glow Evaluator）**：为四端 `CursorPortalOverlay` 统一输出归一化光强 $\alpha \in [0, 1]$ 与屏幕渲染矩形（严格遵循 `DESIGN.md` 单色极简规范，无蓝光/彩色霓虹）：
  - 平行范围：仅在共享接缝投影区间两端各外延 `8.0 pt` 内激活；
  - 垂直迟滞带：光标进入 `<= 28.0 pt` 激活、离开 `> 32.0 pt` 熄灭（`4.0 pt` 迟滞带防边缘闪烁），距接缝 `<= 4.0 pt` 达到满亮 $\alpha = 1.0$；
  - 平滑衰减曲线采用三次 Smoothstep：
    $$t = \operatorname{clamp}\!\left(\frac{d_{\text{fade}} - d_\perp}{d_{\text{fade}} - 4.0},\ 0,\ 1\right), \qquad \alpha(d_\perp) = t^2(3 - 2t)$$
    其中激活态 $d_{\text{fade}} = 28.0\text{ pt}$、保持态 $d_{\text{fade}} = 32.0\text{ pt}$。
- **光学标尺实屏校准（`0x14 calibrationStateSync` / `0x15 calibrationCursorSync`）**：`midisplay-display-sync` 维护全局校准会话状态机——发起端进入校准模式后通过 `0x14` 通知相邻主机同步点亮对齐准星标尺，用户沿物理屏幕边框拖曳对准线时经 `0x15`（16 B 定长光标帧）实时微调相邻屏的 `y_mm` 偏移（精度 `0.5 mm`），确认退出后自增 `layout_revision` 并广播 `0x11 sharedLayoutSync` 全网落盘。

---

### 6.2 M4 跨机显示器协同与防无头断连策略

#### 6.2.1 跨机 DDC/CI 反向拉回中继（`0x12 / 0x13`）

当共享物理显示器当前信号源位于主机 $B$（例如 Windows PC 占用了 HDMI1）而用户希望从主机 $A$（例如 macOS 笔记本）一键将显示器切回 DP 时，主机 $A$ 的物理视频通道此时无有效 HPD/I2C 链路，无法直发本机 DDC。`midisplay-display-sync` 提供基于 `SharedMonitorGroup` 的跨机 DDC 中继路由：

1. **请求帧 `0x12 DdcRelayRequest`**：携带 `request_id: u64`、`target_pnp_id`、`target_serial`、`vcp_opcode: u8`（默认 `0x60` 切源，同时支持 `0x62` 音量、`0x8D` 静音及 LG 扩展 `0xF4` 16-bit 写值）、`vcp_value: u16`、`timeout_ms: u32`（默认 `2500 ms`）。
2. **中继执行与幂等回执 `0x13 DdcRelayAck`**：目标主机 $B$ 收到 `0x12` 后经由 Control Plane Intent 委托本地薄壳执行一次 I2C/DDC 写操作（macOS `IOAVService` / Windows `SetVCPFeature` / Linux `/dev/i2c-*`），并将执行结果（`ok`、`error_code`、`elapsed_ms`）封装为 `0x13` 回传。若多台在线主机同时命中同一共享显示器，由当前持有活跃视频通道的主机优先应答，避免并发 I2C 总线争用。

#### 6.2.2 `PortHostSync` 45 秒租约与 `OffHostDisconnectPolicy` 防无头状态机

将现网 `macos/Sources/Core/PortHostSync.swift` / `OffHostDisconnectPolicy.swift` 与 `windows/PortHostSync.h` / `OffHostDisconnect.h` 的纯决策内核整体迁入 `midisplay-display-sync`：

- **`PortHostSync` 端口归属同步**：
  - 统一管理智能显示器端口集合 `[23 (HDMI1), 24 (HDMI2), 29 (DP), 30 (USB-C)]`（Redmi G Pro 27U 默认物理端口 `{23, 24, 29}`）；
  - **45 秒租约 / 9 秒续租**：每个活跃主机每 `9 s` 经 BLE（`PORT_HOST <port> <os> <hostId>`）或 ADB 共享键 `midisplay_port_hosts` 续租一次，租约 TTL 为 `45 s`（基于显示器端单调 `/proc/uptime` 秒数抗墙钟跳变）；
  - **Choice-B 粘性归属**：即使某端口当前未处于活动显示源，只要线缆物理插拔探测（`dumpsys tv_input` `state: 0`）未报告拔线且租约未过期，持续保留端口→主机 OS 粘性绑定，支撑主面板精确标注每个端口挂接的是 Mac / Win / Linux / 鸿蒙。
- **`OffHostDisconnectPolicy` 防无头断连状态机**：
  - **0 ms 瞬时重连**：只要检测到显示器切回本机端口、用户关闭功能开关、失去端口归属或请求拓扑重建，**零延迟（0 ms）**立即发出 `Reconnect` 动作恢复虚拟拓扑；
  - **900 ms 防抖软断连**：检测到信号源切往异机（`OnOtherHost`）且非用户手动保持态（`manual_stay_on_source`）时，开启 `900 ms` 防抖窗（吸收切源过程瞬态抖动）后触发软断开（macOS `CGConfigureDisplayEnabled(false)` / Windows `SetDisplayConfig` 逻辑断开），防止光标和窗口掉进不可见的黑屏；
  - **双重防无头守卫（Dual Headless Guard）**：决策引擎硬性校验——**绝不允许断开本机最后一块可见活跃显示器**（包括笔记本合盖 Clamshell 场景），且单次拓扑批次中预留至少 1 块非软断开活跃屏；
  - **15 秒离线安全逃生舱（Offline Safety Timeout）**：若显示器 BLE/ADB 与对端 Peer 同时失联超过 `15,000 ms`，无条件自动触发 `Reconnect(OfflineSafetyTimeout)` 恢复本地显示输出，彻底杜绝因控制通道中断导致屏幕永久黑屏死锁。

---

### 6.3 M5 $N$ 节点无主从对等键鼠（Symmetric KVM）与极速输入管线（`midisplay-synergy`）

#### 6.3.1 $N$ 节点 `PooledLedger` 状态模型与四维严格全序仲裁键

将现网双机 `SymmetricKvmArbitration.swift` / `SoftKvmEngine.cpp` 泛化为 $N \ge 2$ 节点无主从共享输入池，消除一切「主控端 / 被控端」静态角色：

```rust
pub enum PoolMode {
    Locked,             // 隔离态：各主机键鼠独立控制本机
    PooledOpen,         // 全网共享态：N 节点物理键鼠汇聚为统一虚拟焦点，可自由跨缝
    PooledCursorLocked, // 光标锁定态：键鼠继续全网汇聚，但锁定当前 active_focus_host_id 不跨缝
}

pub struct PooledLedger {
    pub mode: PoolMode,
    pub active_focus_host_id: PeerHostId,   // 当前焦点所在目标主机（唯一接收指针与合成键盘的宿主机）
    pub initiator_host_id: PeerHostId,      // 触发本轮焦点迁移或锁定的发起主机
    pub focus_epoch: u64,                   // 严格单调焦点代际，过滤过期在途 0x30/0x31/0x32 帧
    pub active_agent_lease: Option<AgentControlLease>, // Phase 5 预留插槽，Phase 0-4 恒为 None
}
```

全网任意输入事件（鼠标抢占竞争、多键盘并打合并、或 Phase 5 AI Agent 虚拟输入）在任意节点上都使用**同一确定性四维严格全序仲裁键** $\mathcal{K}(e)$ 排序：
$$\mathcal{K}(e) = \bigl(\text{actor\_tier}(e),\ \tilde{t}_{\text{unified}}(e),\ \text{prio\_rank}(e),\ \text{source\_seq}(e)\bigr)$$
各分量冻结定义如下：
1. $\text{actor\_tier}(e) \in \{0, 1\}$：`ActorKind::Human = 0` 严格小于 `ActorKind::AiAgent = 1`（人类永远绝对优先）；
2. $\tilde{t}_{\text{unified}}(e) = t_{\text{unified}}(e) - \bigl(N - 1 - \text{prio\_rank}(e)\bigr) \cdot \varepsilon_{\text{step}}$：由 M2 `UnifiedClockEngine` 投影的统一微秒时间戳；在同步误差容忍窗 $\varepsilon$ 内通过确定性微偏移打破平局，且保证同源事件单调钳位；
3. $\text{prio\_rank}(e) \in 0..N$：在线 $N$ 节点按固定稳定偏序排名（异构环境保留 `macos` 优先兼容现网，其余按小写 `PeerHostId` 字典序升序编号 `0, 1, ..., N-1`）；
4. $\text{source\_seq}(e) \in \mathbb{u32}$：单源严格递增序列号，确保同源事件 100% 保持单机物理因果序。

#### 6.3.2 三大仲裁组件：`MotionLeaseArbiter`、`UnifiedKeyMergeQueue`、`PerSourceKeyTracker`

- **`MotionLeaseArbiter`（$N$ 鼠标 0 ms 乐观起手 + 绝对互斥）**：
  - **0 ms 乐观起手**：空载时任意节点鼠标微动立即本地起手并广播租约声明，**零 RTT 等待**；
  - **150 ms 无按键空闲过期**：持锁鼠标连续 `150,000 µs` 无移动且 `holder_buttons_mask == 0` 自动释放租约；
  - **拖拽期无限冻结**：只要 `holder_buttons_mask != 0`（按住左/右/中/侧键拖拽文本、窗口或文件），租约**永不过期**，其余 $N-1$ 台主机的鼠标移动与点击在底层钩子直接返回 `MD_HOOK_SWALLOW` 彻底吞并；
  - **RTT 眩光期全序抢占**：若两只鼠标在飞行竞争窗 $W_{\text{race}} = \operatorname{clamp}(\text{RTT}_{\min} + 4\text{ ms},\ 6\text{ ms},\ 60\text{ ms})$ 内同时乐观起手，两端按 $\mathcal{K}(e)$ 独立裁决出唯一胜者，败者自动撤销乐观按下的按键位掩码并静默退让，**全网最终 100% 一致无双光标抖动**。
- **`UnifiedKeyMergeQueue`（单键盘 0.00 ms 直通 + 多键盘无竞态因果合流）**：
  - **单键盘零开销直通**：当最近 `500 ms` 内仅检测到 1 台主机产生键盘事件时，所有按键**绕过排序缓冲 `0.00 ms` 直接注入**；
  - **双/多键盘共活跃水印合并**：当 `>= 2` 台主机的物理键盘在 `500 ms` 共活跃窗内同时敲击时，自动切入因果水位合并缓冲（自适应水位延迟 $W_{\text{wm}} = \operatorname{clamp}(\frac{1}{2}\text{RTT}_{\text{max}} + 1.5\text{ ms},\ 2\text{ ms},\ 8\text{ ms})$），按 $\mathcal{K}(e)$ 严格保序出队，确保跨机高速切屏打字（如在 Mac 敲快捷键同时在 Win 敲字母）零乱序、零丢失。
- **`PerSourceKeyTracker`（每源 256-bit HID 位图与防粘滞键看门狗）**：
  - 为每个 `(source_host_id, actor_id)` 维护独立 `[u64; 4]`（256-bit）USB HID Page `0x07` 按键按下位图；
  - 修饰键 `0xE0..0xE7`（左右 `Ctrl`/`Shift`/`Alt`/`GUI`）按所有活跃源做 **引用计数 OR 合并**——仅当最后一个按住 `LShift` 的源抬起时才向目标焦点 OS 注入 `KeyUp`，完美支持「一台电脑按住 `Shift` + 另一台电脑点鼠标/敲按键」；
  - 跨 OS `Cmd ↔ Ctrl` 对合映射（`0xE3/0xE7 ↔ 0xE0/0xE4`，可按对端 OS 动态启用，与现网 `swapCmdCtrl` 对齐）；
  - **1,500 ms 防粘滞键看门狗**（`100 ms` 保活心跳 × 15）：若某源主机网络断连或超时静默，只针对该源位图中残留的按下键下发精准 `KeyUpSweep`，绝不误伤其他仍在线的人类键盘。

#### 6.3.3 自适应回报率、安全逃生与四端 USB HID Page `0x07` 键码矩阵

- **自适应回报率控制器（Adaptive Polling Rate Coalescer）**：
  - **有线直连（Tier 0/1，RTT `< 2 ms`、零丢包）**：启用 **`1000 Hz`（`0 µs` 合并窗）**直通模式（控制与按键状态走 `TCP 49528` `TCP_NODELAY`；纯相对鼠标移动增量可复用单端口 `UDP 49530` 发送带 `"MDK1"` 4B 魔数 + `MDF3` 同源 AEAD 认证的微帧，接收端按首 4 字节魔数 `"MDA1"|"MDA2"|"MDK1"|"MDV1"` 零开销分流，按键与点击仍走可靠 TCP `0x32` 保因果零丢键），满足 120Hz/160Hz/240Hz 高刷电竞屏丝滑跟手；
  - **Wi-Fi / 抖动链路（Tier 2）**：依据 M1 实时链路诊断（P95 RTT 与突发抖动）无感动态降档至 **`500 Hz`（`2 ms` 合并）** 或 **`250 Hz`（`4 ms` 合并，对齐现网基准）**，滚轮独立采用 `16 ms`（~60Hz）平滑聚合与单帧 `<= 3` 离散刻度限幅；链路恢复稳定 3 秒后自动无感升档回 `1000 Hz`。
- **全局安全控制与自注入回环免疫**：
  - 光标锁定快捷键：macOS 默认 `⌃+⇧+⌘+K` / Windows & Linux 默认 `Ctrl+Alt+Shift+K`（在 `PooledOpen ↔ PooledCursorLocked` 间瞬时切换，兼顾 FPS 游戏与单屏专注工作）；
  - **硬编码 `3×Esc`（`800 ms` 滑动窗）紧急逃生**：在任意节点物理键盘 800 ms 内连按 3 次 `Esc`，内核立即强制退回 `Locked` 态、广播全源 `KeyUpSweep`、恢复本机可见光标并吊销任何 AI Agent 租约；
  - **自注入魔数 `0x4D494453`（`"MIDS"`）**：四端注入引擎必须为合成事件打上 `0x4D494453` 标记（macOS `CGEventSourceUserData` / Windows `dwExtraInfo` / Linux `libei` 独立客户端上下文隔离 / 鸿蒙注入源标识），捕获钩子见此标记一律 `MD_HOOK_PASS_THROUGH` 且绝不二次入队。
- **四端统一 USB HID Usage Page `0x07` 键码转换表（代表键值契约；注：各 OS 物理键码非单调连续，完整 116+ 键静态查表数组位于 `midisplay-synergy/src/hid_map.rs`）**：

| 逻辑按键类别 | 线协议标准（USB HID `0x07`） | macOS (`CGKeyCode` 代表值) | Windows (Set-1 Scan + Ext / VK 代表值) | Linux (`evdev` `KEY_*` 代表值) | 鸿蒙 (`OH_Input` KeyCode) |
|---|---|---|---|---|---|
| 字母（例：`A`, `B`, `Z`） | `0x04..0x1D`（连续） | `0x00, 0x0B, 0x06`（ANSI 非连续表） | Scan `0x1E, 0x30, 0x2C` / `VK_A..Z` | `KEY_A(30), KEY_B(48), KEY_Z(44)` | `2017..2042`（连续） |
| 数字（例：`1`, `2`, `0`） | `0x1E..0x27`（`1..9, 0`） | `0x12, 0x13, 0x1D`（非连续表） | Scan `0x02..0x0B` / `VK_1..9, VK_0` | `KEY_1(2)..KEY_9(10), KEY_0(11)` | `2001..2009, 2000` |
| `Return` / `Esc` / `Back` / `Tab` | `0x28 / 0x29 / 0x2A / 0x2B` | `0x24 / 0x35 / 0x33 / 0x30` | `0x1C / 0x01 / 0x0E / 0x0F` | `28 / 1 / 14 / 15` | `2054 / 2070 / 2055 / 2049` |
| 方向键 `Right/Left/Down/Up` | `0x4F / 0x50 / 0x51 / 0x52` | `0x7C / 0x7B / 0x7D / 0x7E` | `E0+4D / E0+4B / E0+50 / E0+48` | `106 / 105 / 108 / 103` | `2015 / 2014 / 2013 / 2012` |
| 左修饰 `LCtrl/LShift/LAlt/LGUI` | `0xE0 / 0xE1 / 0xE2 / 0xE3` | `0x3B / 0x38 / 0x3A / 0x37` | `0x1D / 0x2A / 0x38 / E0+5B` | `29 / 42 / 56 / 125` | `2072 / 2047 / 2045 / 2076` |
| 右修饰 `RCtrl/RShift/RAlt/RGUI` | `0xE4 / 0xE5 / 0xE6 / 0xE7` | `0x3E / 0x3C / 0x3D / 0x36` | `E0+1D / 0x36 / E0+38 / E0+5C` | `97 / 54 / 100 / 126` | `2073 / 2048 / 2046 / 2077` |
| 功能键（例：`F1..F10`, `F11`, `F12`） | `0x3A..0x45`（连续） | `0x7A, 0x78, ..., 0x6D, 0x67, 0x6F` | `0x3B..0x44`, `0x57(F11)`, `0x58(F12)` | `59..68(F1..10)`, `87(F11)`, `88(F12)` | `2090..2101`（连续） |

---

### 6.4 M6 剪贴板防回环与千兆/雷电级多流文件传输引擎

#### 6.4.1 剪贴板 4 层防回环状态机（Loop-Free Clipboard FSM）

`midisplay-synergy` 统一管理 $N$ 节点剪贴板同步，消除现网双端各自维护防回环逻辑造成的细微漂移：

1. **第 1 层 — 密码管理器与敏感瞬态隐私过滤**：各端薄壳上报剪贴板 MIME/UTI 格式列表，命中 `org.nspasteboard.ConcealedType`、`com.agilebits.onepassword*`、Windows `ExcludeClipboardContentFromMonitorProcessing` / `CanIncludeInClipboardHistory = 0`、Linux `x-kde-passwordManagerHint`、或同时具备 `AutoGeneratedType + TransientType` 时**原地静默丢弃**，绝不跨网传输。
2. **第 2 层 — 自写回声守卫（Self-Write Echo Guard）**：内核写入远端内容到本地剪贴板前，记录 `(expected_change_count, blake3_digest)` 一次性核销凭证；随后 OS 回调触发本地变更事件时，若 `changeCount` 递增且内容摘要命中核销凭证，立即消费凭证并短路返回，彻底阻断 $A \to B \to A$ 乒乓风暴。
3. **第 3 层 — 单调逻辑时钟 LWW（Last-Copy-Wins）**：每次真实本地复制执行 `logical_clock = max(logical_clock, last_remote_clock) + 1`，全网冲突比较 `(logical_clock, origin_host_id)` 全序，确保 $N$ 节点在并发复制后收敛至同一版本。
4. **第 4 层 — 三级载荷分级路由**：
   - `<= 768 KiB` 纯文本：直接走低延迟 Control 通道 `0x20 ClipboardText`，毫秒级到达；
   - 大图片（PNG）或 `> 768 KiB` 超长文本：走 Bulk 通道 `0x21..0x23 ClipboardBlob` 流式分块传输；
   - 文件 / 文件夹复制：**零拷贝 `< 0.2 ms`** 仅在源端生成 64-hex 一次性/短生命周期能力令牌（`authorized_tokens` 容量 16、TTL `600 s`）并经 `0x24 RemoteFileIndex` 广播元数据摘要，仅在目标端用户实际执行粘贴时按需拉取真实字节。

#### 6.4.2 跨屏拖拽与跨机粘贴统一千兆/雷电级多流传输内核

跨屏拖拽（4 象限无角色路由 `0x2B dragSessionSync`［含 `enter | cancel | resume_source | commit_source_cancel` 子类型］与 `0x2C dragDropCommit`，专用 `30 s` 一次性 `drag_token` 隔离池）与跨机粘贴（`0x25..0x2A`）共享同一 `FileStreamEngine` 传输内核：

- **3 级 `P0 > P1 > P2` DRR 公平调度 + 4 发 4 收多流并发**：
  - `P0`（控制与交互帧：manifest、cancel/pause/resume、剪贴板小图）绝对抢占；
  - `P1`（小文件快车道 `<= 32 MiB` 与任意新大传输首段 `2 MiB` 突发额度）与 `P2`（大文件长流）采用赤字轮询（Deficit Round-Robin, 权重 `4:1`），彻底消除大文件拷贝阻塞小文件或剪贴板图片的队头阻塞（HOL Blocking）；
  - 最大 `4` 路并发发送槽 + `4` 路并发接收槽（总上限 `8` 槽，直接映射到 `TrayProtocol::MaxTransferSlots = 8`）。
- **动态分块与海量小文件合并批帧（Small-File Batching，严格对齐 `FramePool` Slab）**：
  - 大文件：单流无竞争时使用 **`256 KiB`** 分块（与 §3.4.2 批量池 `262,172 B` Slab 严格 1:1 对齐，零额外堆分配），通过 4 路并发流与内核 TCP TSO/LRO 卸载轻松跑满 1GbE（`115 MB/s`）、2.5GbE（`280 MB/s`）与 Thunderbolt Bridge 雷电网桥（`900+ MB/s`）；多流并发或 `P1` 排队时自动回落至 `64 KiB` 保证细粒度抢占；
  - 海量小文件（例如 `node_modules` / Git 仓库，文件 `< 32 KiB`）：连续小文件的 `FileTreeEntry` 与载荷合并打入单个 `256 KiB` `0x28 FileChunkData` 批帧（置位 `0x28` 载荷内头部 `chunk_flags` 的 `bit0 = CHUNK_FLAG_BATCH_ENTRIES`，不触碰 `MDF3` 保留位 bit4–7）并在接收端流水线异步刷盘，消除单文件往返 RTT 惩罚，小文件吞吐提升 `5x~10x`。
- **基于磁盘速率的信用窗口流控背压（Credit-Based Flow Control）**：接收端为每个活跃 `stream_id` 维护写盘信用窗口（Windows 守护进程默认 `4 MiB` / 16 块 × `256 KiB`，macOS/Linux 默认 `8 MiB` / 32 块；仅在传输活跃期按需分配，传输结束 10 s 立即归还 OS，空闲常驻 `0 B`），每落盘一批字节通过 `0x2A FileTransferControl(credit_grant)` 返还信用额度；若目标端低速 U 盘写速骤降，发送端自动暂停读盘等待信用，确保 Windows 传输期瞬态缓冲峰值 `< 6 MiB` 且空闲态严格满足 `< 15 MiB` `TrayMemory.ps1` 门禁。
- **`.midisplay-part` 字节偏移断点续传**：接收端落盘至隐藏暂存文件 `<dir>/.<name>.midisplay-part` 并在每 `4 MiB` 记录已校验偏移与运行态摘要；Wi-Fi 闪断触发 M1 Ticket 快恢后，接收端在 `0x25 FilePullRequest` 附带 `(resume_entry_id, resume_offset_bytes, prefix_blake3)`，校验通过即从断点续传，零重复传输已落盘字节。
- **`BLAKE3` 流式校验与 `lz4_flex` 智能自适应压缩（为何不选 Zstd）**：
  - `v3` 对端默认采用 `blake3`（对齐 §2.3：macOS/Windows 启用 `cc` SIMD NEON/AVX2 加速单核 `> 1.5 GB/s`，OHOS 启用 `pure` 零 C/汇编），对现网 `v2` 对端自动协商回退 `SHA-256`；
  - 压缩策略采用 100% safe 纯 Rust `lz4_flex`（不选 Zstd 的原因：`zstd-sys` 引入外部 C 库增加 OHOS/MSVC 交叉构建摩擦，而纯 Rust `ruzstd` 仅支持解码不支持编码；局域网/雷电高带宽下 `lz4_flex` `> 800 MB/s` 压缩吞吐拥有更优的「CPU 耗时 / 传输加速」净收益比）：**① 扩展名 + 魔数双层快速豁免**（`.zip/.7z/.rar/.gz/.zst/.mp4/.mkv/.mov/.jpg/.png/.webp/.heic/.mp3/.flac/.dmg/.pkg/.apk/.pdf` 及对应头部魔数直接跳过）；**② 首 `64 KiB` 采样探测**：对未命中白名单的文件尝试压缩首个 `64 KiB` 块，若压缩比 `< 1.08` 则对该文件后续全部分块在 `0x28` 载荷 `chunk_flags` 中置位 `bit1 = CHUNK_FLAG_RAW` 零 CPU 开销直传，兼顾源代码/日志/数据库高达 `3x~5x` 提速与视频/压缩包 `0%` CPU 浪费。
- **严格路径穿越净化与非覆盖原子提交**：
  - 拒绝空路径、NUL 字节（`0x00`）、前导 `/` 或 `\`、Windows 盘符前缀（`C:`）、`.` / `..` 穿越段及任何符号链接逃逸（递归遍历源目录默认不跟随越界 Symlink）；
  - 当目标 OS 为 Windows 时，清洗 `< > : " | ? *`、裁剪尾随空格与点号，并将 `CON/PRN/AUX/NUL/COM1..9/LPT1..9`（含带扩展名变体如 `nul.txt`）自动加 `_` 前缀规避；目标为 POSIX/macOS 时无损保留 APFS 合法字符；
  - 落盘最终提交在目标目录级别持有防重名锁，采用大小写折叠冲突检测自动生成 `Name (1).ext`，并通过原子非覆盖系统调用完成提交（macOS `renamex_np(..., RENAME_EXCL)` / Linux `renameat2(..., RENAME_NOREPLACE)` / Windows `MoveFileExW` 无 `MOVEFILE_REPLACE_EXISTING`），100% 杜绝并发落盘静默覆写用户原有文件。

---

## 7. FFI 边界契约与四端平台适配蓝图

`core-rs` 通过 **双通道 C ABI（`midisplay-ffi-c`）** 向 macOS（Swift）、Windows（C++20 / WinUI 3）、Linux（C++/Rust/GTK）暴露稳定二进制接口，并为鸿蒙（ArkTS/ArkUI）提供配套的 `midisplay-ffi-ohos` NAPI 封装层。核心原则：**热路径零锁零分配零序列化；冷路径不可变快照与意图指令单向流动**。

### 7.1 双通道 C ABI 设计（`midisplay-ffi-c` + `cbindgen` 冻结头文件契约）

`core-rs/crates/midisplay-ffi-c` 的 `build.rs` 通过 `cbindgen` 自动生成冻结 C99 头文件 `core-rs/include/midisplay_core.h`，并由 CI 比对 `git diff` 确保 ABI 未经显式版本升级不得漂移。以下为冻结后的完整核心头文件契约：

```c
/* core-rs/include/midisplay_core.h — Generated by cbindgen (ABI v1.0, Phase 0-1 subset, append-only) */
#ifndef MIDISPLAY_CORE_H
#define MIDISPLAY_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MD_CORE_ABI_VERSION 0x00010000u
#define MD_SELF_INJECTED_MAGIC 0x4D494453ULL /* "MIDS" */
#define MD_MAX_HOSTS 8u
#define MD_MAX_AUDIO_ENDPOINTS 16u
#define MD_MAX_TRANSFERS 8u

typedef struct MdCoreRuntime MdCoreRuntime;
typedef struct MdAudioCaptureRing MdAudioCaptureRing;
typedef struct MdAudioRenderContext MdAudioRenderContext;

/* Rust 侧对应枚举必须显式标注 #[repr(i32)] 以锁定与 C int 一致的 ABI 宽度 */
typedef enum MdStatus {
    MD_OK = 0,
    MD_ERR_INVALID_ARG = -1,
    MD_ERR_NOT_INITIALIZED = -2,
    MD_ERR_BUFFER_TOO_SMALL = -3,
    MD_ERR_PERMISSION_DENIED = -4,
    MD_ERR_BUSY = -5,
    MD_ERR_IO = -6,
    MD_ERR_PROTO = -7,
    MD_ERR_INTERNAL_PANIC = -99
} MdStatus;

typedef enum MdHookDisposition {
    MD_HOOK_PASS_THROUGH = 0,
    MD_HOOK_SWALLOW = 1
} MdHookDisposition;

typedef enum MdActorKind {
    MD_ACTOR_HUMAN = 0,
    MD_ACTOR_AI_AGENT = 1
} MdActorKind;

typedef enum MdAgentAuthLevel {
    MD_AGENT_AUTH_OFF = 0,          /* 出厂强制默认 */
    MD_AGENT_AUTH_OBSERVE_ONLY = 1,
    MD_AGENT_AUTH_INTERACTIVE = 2
} MdAgentAuthLevel;

typedef enum MdAgentSessionState {
    MD_AGENT_IDLE = 0,
    MD_AGENT_OBSERVE_ONLY = 1,
    MD_AGENT_ACTIVE = 2,
    MD_AGENT_PAUSED_BY_HUMAN = 3,
    MD_AGENT_AWAITING_CONFIRM = 4
} MdAgentSessionState;

typedef struct MdByteSlice {
    uint8_t* ptr;
    size_t len;
    size_t cap;
} MdByteSlice;

typedef struct MdCoreConfig {
    uint32_t abi_version;            /* 必须等于 MD_CORE_ABI_VERSION */
    const char* host_id_utf8;        /* 36-char lowercase UUID */
    const char* host_name_utf8;
    const char* os_tag_utf8;         /* "macos" | "windows" | "linux" | "ohos" */
    const char* data_dir_utf8;       /* 持久化信任库、布局与审计日志目录 */
    uint64_t capability_flags;       /* CapabilityFlags 位图 (见本文 §3.2) */
    uint16_t discovery_udp_port;     /* 默认 49527 */
    uint16_t control_tcp_port;       /* 默认 49528 */
    uint16_t bulk_tcp_port;          /* 默认 49529 */
    uint16_t media_udp_port;         /* 默认 49530（单端口复用，100% 匹配 FirewallHelper.h） */
    uint8_t  agent_auth_level;       /* MdAgentAuthLevel: 0=Off, 1=ObserveOnly, 2=Interactive */
    uint8_t  _reserved[5];
} MdCoreConfig;

typedef void    (*MdSnapshotNotifyFn)(void* user_data, uint64_t new_generation);
typedef void    (*MdInjectWakeFn)(void* user_data);
typedef void    (*MdLogFn)(void* user_data, uint8_t level, const char* domain, const char* msg);
typedef int32_t (*MdSocketQosFn)(void* user_data, uint64_t raw_socket, uint8_t dscp);
/* 生产环境填 NULL（统一使用 midisplay-ffi-c::os_clock），仅确定性宿主机测试注入非 NULL 覆写 */
typedef int64_t (*MdHostMonoUsOverrideFn)(void* user_data);

/* 按需向后兼容扩展的平台能力虚表（通过 struct_size 版本化，Phase 2/3 追加 DDC/剪贴板/Keychain-DPAPI 钩子） */
typedef struct MdShellVTable {
    size_t struct_size; /* 调用方填 sizeof(MdShellVTable) */
    int32_t (*seal_secret)(void* user_data, const uint8_t* plain, size_t plain_len, MdByteSlice* out_sealed);
    int32_t (*unseal_secret)(void* user_data, const uint8_t* sealed, size_t sealed_len, MdByteSlice* out_plain);
    int32_t (*ddc_execute)(void* user_data, const char* display_key_utf8, uint8_t vcp_code, uint16_t value);
    int32_t (*clipboard_write)(void* user_data, const char* mime_utf8, const uint8_t* bytes, size_t len);
} MdShellVTable;

typedef struct MdCoreCallbacks {
    void* user_data;
    MdSnapshotNotifyFn     on_snapshot_changed;
    MdInjectWakeFn         on_inject_ready;
    MdLogFn                on_log;
    MdSocketQosFn          apply_socket_qos;      /* Windows qWAVE DSCP 标记回调（可为 NULL） */
    MdHostMonoUsOverrideFn now_mono_us_override;  /* 默认 NULL 走内置 os_clock */
    const MdShellVTable*   shell_vtable;          /* Phase 0-1 可为 NULL；Phase 2+ 挂载平台扩展钩子 */
} MdCoreCallbacks;

/* ---------------- Data Plane: 1000Hz KVM 热路径（纯栈值，零堆分配） ---------------- */

typedef struct MdLocalHidEvent {
    uint8_t  kind;           /* 1=MouseMoveAbs, 2=MouseMoveRel, 3=MouseBtn, 4=Wheel, 5=KeyDown, 6=KeyUp */
    uint8_t  actor_kind;     /* MdActorKind: 本地物理钩子恒填 MD_ACTOR_HUMAN (0) */
    uint16_t hid_usage;      /* USB HID Page 0x07 键码或按钮掩码 */
    int32_t  x;              /* OS 指针绝对 X 或水平滚轮量 */
    int32_t  y;              /* OS 指针绝对 Y 或垂直滚轮量 */
    int32_t  dx;             /* 鼠标相对增量 dX */
    int32_t  dy;             /* 鼠标相对增量 dY */
    uint32_t flags;          /* bit0=self_injected(MIDS), bit1=is_touchpad_smooth, bit2=from_elevated_desktop */
    int64_t  host_mono_us;
} MdLocalHidEvent;

typedef struct MdInjectEvent {
    uint8_t  kind;           /* 1=MoveRel, 2=MoveAbsWarp, 3=MouseBtn, 4=Wheel, 5=KeyHid, 6=KeyUpSweep, 7=CursorVis */
    uint8_t  actor_kind;     /* MdActorKind */
    uint16_t hid_usage;
    int32_t  param1;
    int32_t  param2;
    int32_t  param3;
    uint32_t flags;          /* 恒附带 MD_SELF_INJECTED_MAGIC 语义要求 */
    uint32_t _reserved;      /* 显式对齐填充，消除 64-bit 平台隐式 padding */
    uint64_t actor_id_short; /* 0 = Human, 非 0 = AI Agent 短标识 */
} MdInjectEvent;

/* ---------------- Data Plane: RT 音频结果 ---------------- */

typedef struct MdRenderResult {
    uint32_t frames_written;
    int32_t  sync_error_us;      /* 当前估计的声学播放误差（µs） */
    uint8_t  sync_mode_active;   /* 0=Solo低延迟直通, 1=MultiSink同步播放 */
    uint8_t  underrun_occurred;  /* 1=本帧发生欠载并已做微淡出保护 */
    uint16_t _reserved;
} MdRenderResult;

/* ---------------- Control Plane: 不可变 POD 快照（零动态指针） ---------------- */

typedef struct MdActiveAgentSessionSummary {
    uint8_t  state;                /* MdAgentSessionState */
    uint8_t  auth_level;           /* MdAgentAuthLevel: 0=Off, 1=ObserveOnly, 2=Interactive */
    uint16_t _pad;
    uint32_t action_count;         /* 本会话累计已放行动作次数 */
    int64_t  last_action_mono_us;
    char     agent_name[32];       /* UTF-8 空终止短名（如 "Claude Desktop"） */
    char     target_host_id[40];   /* 被控宿主机 UUID */
    char     target_display_key[64];
} MdActiveAgentSessionSummary;

typedef struct MdCoreSnapshotHeader {
    uint64_t generation;           /* 严格单调递增版本号 */
    uint32_t connected_peer_count;
    uint32_t active_transfer_count;
    uint8_t  kvm_pool_mode;        /* 0=Locked, 1=PooledOpen, 2=PooledCursorLocked */
    uint8_t  audio_sync_group_active;
    uint16_t kvm_polling_rate_hz;  /* 1000 | 500 | 250 */
    int32_t  worst_audio_sync_err_us;
    int32_t  min_peer_rtt_us;
    uint32_t _reserved;            /* 显式对齐至 32 B */
} MdCoreSnapshotHeader;

typedef struct MdCoreSnapshotPod {
    MdCoreSnapshotHeader header;
    char active_focus_host_id[40];
    uint8_t  remote_file_armed;
    uint8_t  clipboard_sync_enabled;
    uint8_t  screen_calibration_active;
    uint8_t  _pad;
    uint32_t remote_file_item_count;
    uint64_t remote_file_known_bytes;
    MdActiveAgentSessionSummary active_agent_session; /* Phase 5 透明视觉反馈预留槽 */
} MdCoreSnapshotPod;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(MdLocalHidEvent) == 32, "MdLocalHidEvent ABI size drift");
_Static_assert(sizeof(MdInjectEvent) == 32, "MdInjectEvent ABI size drift");
_Static_assert(sizeof(MdCoreSnapshotPod) == 240, "MdCoreSnapshotPod ABI size drift");
#elif defined(__cplusplus)
static_assert(sizeof(MdLocalHidEvent) == 32, "MdLocalHidEvent ABI size drift");
static_assert(sizeof(MdInjectEvent) == 32, "MdInjectEvent ABI size drift");
static_assert(sizeof(MdCoreSnapshotPod) == 240, "MdCoreSnapshotPod ABI size drift");
#endif

/* ---------------- Control Plane: 单向 Intent 指令 ---------------- */

typedef struct MdIntent {
    uint32_t kind;            /* Peer / Audio / KVM / Clipboard / File / Display / Agent 枚举码 */
    uint32_t flags;
    int64_t  int_arg0;
    int64_t  int_arg1;
    const uint8_t* payload_ptr; /* 可选 UTF-8 JSON 扩展载荷（仅本次调用有效，不留存） */
    size_t         payload_len;
} MdIntent;

/* ---------------- 导出函数表（全部经过 ffi_guard! Panic 防火墙保护） ---------------- */

MdStatus md_core_create(const MdCoreConfig* cfg, MdCoreCallbacks cbs, MdCoreRuntime** out_handle);
MdStatus md_core_shutdown(MdCoreRuntime* handle);
void     md_core_destroy(MdCoreRuntime* handle);

/* Audio Data Plane (100% Lock-Free & Wait-Free on RT Threads) */
MdStatus md_audio_register_local_endpoint(
    MdCoreRuntime* handle, uint32_t endpoint_slot, uint8_t is_input,
    uint32_t sample_rate_hz, uint16_t channels, uint32_t initial_hw_latency_us,
    const char* global_id_utf8, const MdAudioCaptureRing** out_capture_ring,
    const MdAudioRenderContext** out_render_ctx);
MdStatus md_audio_update_endpoint_latency(
    MdCoreRuntime* handle, uint32_t endpoint_slot, uint32_t hw_latency_us);
uint32_t md_audio_push_sys_capture_f32(
    const MdAudioCaptureRing* ring, const float* interleaved_lr, uint32_t frames, int64_t host_mono_us);
uint32_t md_audio_push_mic_capture_f32(
    const MdAudioCaptureRing* ring, const float* interleaved_lr, uint32_t frames, int64_t host_mono_us);
MdRenderResult md_audio_render_mix_f32(
    const MdAudioRenderContext* ctx, uint32_t endpoint_slot,
    float* out_interleaved_lr, uint32_t frames, int64_t dac_output_mono_us);

/* KVM Data Plane (1000Hz Hot Path) */
MdHookDisposition md_kvm_on_local_hid_event(MdCoreRuntime* handle, const MdLocalHidEvent* ev);
MdStatus md_kvm_pop_inject_batch(
    MdCoreRuntime* handle, MdInjectEvent* out_buf, uint32_t cap, uint32_t* out_count);

/* Control Plane (UI-Decoupled Snapshot & Intent) */
MdStatus md_core_read_snapshot_pod(const MdCoreRuntime* handle, MdCoreSnapshotPod* out_pod);
MdStatus md_core_read_snapshot_json(
    const MdCoreRuntime* handle, uint64_t since_gen, MdByteSlice* out_utf8);
void     md_core_free_slice(MdByteSlice slice);
MdStatus md_core_dispatch_intent(MdCoreRuntime* handle, const MdIntent* intent);

#ifdef __cplusplus
}
#endif
#endif /* MIDISPLAY_CORE_H */
```

#### 7.1.1 UI 重构零阻塞解耦契约

针对正在并行推进的 Windows WinUI 3 与 macOS SwiftUI 界面重构，`midisplay-ffi-c` 建立严格的 **CQRS 单向视图解耦契约**：
- **读路径（不可变快照）**：Rust 内核内部通过 `arc_swap::ArcSwap<CoreStateSnapshot>` 无锁发布版本戳 `generation`。托盘或 ViewModel 收到 `on_snapshot_changed(gen)` 后按需拉取：① 高频摘要直接调用 `md_core_read_snapshot_pod`（零堆分配拷贝至栈上 `MdCoreSnapshotPod`，在 Windows 托盘进程 `TrayHost.cpp` 中可直接字段映射填装至既有 `TrayProtocol::Snapshot` 经 `WM_COPYDATA` 推送给 `--ui` 子进程，**完全不打破现有双进程边界**）；② 复杂列表（多节点设备清单、音频矩阵槽位、8 槽文件传输进度明细）在 UI 展开时按 `since_gen` 调用 `md_core_read_snapshot_json` 增量读取。
- **写路径（意图指令）**：UI 层不持有任何协议状态机或网络 Socket，所有按钮点击、滑块拖动、布局提交均封装为单一 `MdIntent` 投递给 `md_core_dispatch_intent`，内核异步处理后通过新的 `generation` 回推界面。两边的 UI 布局/控件样式可随时自由迭代，与底层协议演进彻底零耦合。

#### 7.1.2 内存所有权 4 条铁律与 FFI Panic 防火墙

1. **谁分配谁释放**：Rust 分配返回给宿主的任何堆内存（如 `MdByteSlice`）必须且只能通过 `md_core_free_slice` 交还 Rust 全局分配器释放，严禁宿主调用 `free()`/`delete[]`。
2. **借用指针绝不跨调用留存**：`MdCoreConfig`、`MdIntent.payload_ptr`、`MdLocalHidEvent*` 等入参指针仅在当次 FFI 调用栈帧内有效，Rust 若需持久化必须在返回前完成深拷贝。
3. **RingBuffer 生命周期严格绑定**：`md_audio_register_local_endpoint` 返回的 `MdAudioCaptureRing*` 与 `MdAudioRenderContext*` 生命周期受 `MdCoreRuntime*` 约束；调用 `md_core_destroy` 前宿主必须先停止 CoreAudio/WASAPI 回调线程并执行 `md_core_shutdown` 排空。
4. **FFI Panic 防火墙（Zero Unwind Across C ABI）**：所有 `extern "C"` 导出函数一律包裹在统一声明宏 `ffi_guard!` 内，使用 `std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| ...))` 捕获任何 Rust Panic，写入脱敏崩溃摘要至 `on_log` 回调并安全返回 `MD_ERR_INTERNAL_PANIC`（热路径返回 `MD_HOOK_PASS_THROUGH` 或静音帧），并在 `Cargo.toml` 生产配置中启用 `panic = "unwind"` 搭配防火墙或独立审计零 `unwrap()`，严禁未定义行为的跨 C ABI 栈展开崩溃宿主进程。

---

### 7.2 macOS 原生薄壳适配、纯 `swiftc` Universal 构建与 `$0` 稳定签名集成

macOS 端严格延续本项目**无 Xcode 工程、纯 CommandLineTools `swiftc` 直编通用二进制 + `$0` 免费稳定代码签名**的工程红线（与 `build.sh`、`test.sh` 及 `AGENTS.md` 100% 契合）。

#### 7.2.1 交叉编译脚本与 `module.modulemap` 契约

在 `core-rs/include/module.modulemap` 中声明 Clang 模块，使 Swift 代码可直接 `import MiDisplayCoreFFI` 而无需 Bridging Header 或 Xcode 工程：

```modulemap
module MiDisplayCoreFFI [system] {
    header "midisplay_core.h"
    export *
}
```

新增 `scripts/build-rust-core-macos.sh`（镜像现有 `scripts/build-aec3-macos.sh` 模式），编译产物静态合并为单个 Fat Archive `build/rust-core/libmidisplay_core.a`：

```zsh
#!/bin/zsh
set -euo pipefail
ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
export MACOSX_DEPLOYMENT_TARGET=13.0
ARCHS=(${=ARCHS:-arm64 x86_64})
OUT_DIR="${ROOT_DIR}/build/rust-core"
mkdir -p "$OUT_DIR"
FEATURES_ARGS=(${=RUST_CORE_FEATURES:+--features "$RUST_CORE_FEATURES"})
LIBS=()
for arch in "${ARCHS[@]}"; do
  rust_target="${arch}-apple-darwin"
  [[ "$arch" == "arm64" ]] && rust_target="aarch64-apple-darwin"
  rustup target add "$rust_target" >/dev/null 2>&1 || true
  # 必须在 core-rs 目录内执行以生效 rust-toolchain.toml (1.81.0) 与 .cargo/config.toml
  (cd "${ROOT_DIR}/core-rs" && cargo build -p midisplay-ffi-c --release --target "$rust_target" "${FEATURES_ARGS[@]}")
  LIBS+=("${ROOT_DIR}/core-rs/target/${rust_target}/release/libmidisplay_core.a")
done
lipo -create "${LIBS[@]}" -output "${OUT_DIR}/libmidisplay_core.a"
```

#### 7.2.2 `build.sh` / `test.sh` 静态链接改造与 `$0` 稳定签名验收红线

- **`build.sh` 集成**：Phase 0 冒烟期紧随 `scripts/build-aec3-macos.sh` 调用 `ARCHS="${ARCHS:-arm64 x86_64}" "${ROOT_DIR}/scripts/build-rust-core-macos.sh"`；**进入 Phase 1 W3 后**，传 `RUST_CORE_FEATURES=bundled-aec3` 由 `libmidisplay_core.a` 统一内聚 `midisplay_aec3.cc`，同时**删除 `scripts/build-aec3-macos.sh` 调用与 `-L build/aec3 -lmidisplay_aec3_${arch}`**（杜绝 `md_aec3_*` 双副本 ODR 风险）。Rust `std` 所需系统链接标志由 CI 对齐 `(cd core-rs && cargo rustc -p midisplay-ffi-c --release --target aarch64-apple-darwin -- --print native-static-libs)` 输出断言（零额外第三方动态库）：
  ```zsh
  # Phase 1 W3 起（开启 bundled-aec3 后统一由 libmidisplay_core.a 提供 AEC3 + Rust 内核）：
  swiftc -O -swift-version 5 -parse-as-library \
    "${SDK_ARGS[@]}" \
    -target "${arch}-apple-macos13.0" \
    -I "${ROOT_DIR}/core-rs/include" \
    -L "${ROOT_DIR}/build/rust-core" -lmidisplay_core \
    -lc++ \
    "${CORE_SOURCES[@]}" "${APP_SOURCES[@]}" \
    -o "$SLICE_DIR/MiDisplay-$arch"
  ```
- **`test.sh` 集成**：使用 `ARCHS="$HOST_ARCH" "${ROOT_DIR}/scripts/build-rust-core-macos.sh"` 仅编译宿主单架构静态库，使 `./test.sh` 保持秒级增量编译。
- **`$0` 免费稳定签名与免重授权红线校验**：
  1. `build/MiDisplay.app` 包内**严格仅保留两个 Mach-O 可执行文件**：`Contents/MacOS/MiDisplay` 与 `Contents/Resources/adb`，**零 `.dylib`、零 `.framework`**；
  2. 分层签名顺序不变：先单独签 `Contents/Resources/adb`，再签 `build/MiDisplay.app`（禁止 `--deep` 叠加 `-r`）；
  3. 对 `Apple Development:` 证书继续显式写入锚定 `subject.OU` 的 Designated Requirement：
     `designated => identifier "com.midisplay.app" and anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.1] /* exists */ and certificate leaf[subject.OU] = "<OU>"`
  4. 构建后强制断言 `codesign --verify --deep --strict build/MiDisplay.app` 退出码 `0` 且稳定签名下 `codesign -dr - build/MiDisplay.app` **绝不含 `cdhash`**，保证「设备控制和数据访问（辅助功能）」与「系统音频采集」TCC 权限在应用内一键更新、`.pkg` 安装与 `./install.sh` 覆盖升级后 100% 免重授权。

---

### 7.3 Windows 原生薄壳适配、MSVC `/MD` 静态链接、`InputService` 边界与 Defender 零误报

#### 7.3.1 MSVC 动态 CRT `/MD`（`MultiThreadedDLL`）对齐铁律

核查 `windows/MonitorSwitch.vcxproj`（第 52 行 `WholeProgramOptimization`、第 99 行 Debug `RuntimeLibrary`、第 107 行 Release `RuntimeLibrary`）可确认：`MiDisplay.exe` 现网仅配置 `x64`（`ARM64` 平台配置在 Phase 4 前新增），在 `Release|x64` 下使用 **`<RuntimeLibrary>MultiThreadedDLL</RuntimeLibrary>`（`/MD`）** 与 **`<WholeProgramOptimization>true</WholeProgramOptimization>`（`/GL` LTCG）**，在 `Debug|x64` 下使用 `MultiThreadedDebugDLL`（`/MDd`）。

- **严禁启用 `+crt-static`**：Rust `x86_64-pc-windows-msvc`（及后续 `aarch64-pc-windows-msvc`）默认链接动态 CRT（`-C target-feature=-crt-static`），与 `/MD` **天然 100% 匹配**；若误加 `+crt-static` 将把静态 `libcmt.lib` 带入链接，立即与 WinUI 3 / `msvcrt.lib` 冲突并触发 `LNK4098` / `LNK2038 RuntimeLibrary mismatch` 链接失败。
- **MSBuild 链接配置**：
  - `<AdditionalIncludeDirectories>` 增补 `$(ProjectDir)..\core-rs\include`；
  - `<AdditionalLibraryDirectories>` 增补 `$(ProjectDir)..\core-rs\target\x86_64-pc-windows-msvc\release`；
  - `<AdditionalDependencies>` 增补 `midisplay_core.lib` 及 `(cd core-rs && cargo rustc -p midisplay-ffi-c --release --target x86_64-pc-windows-msvc -- --print native-static-libs)` 输出的系统导入库（CI 自动断言，典型净增 `midisplay_core.lib; userenv.lib; ntdll.lib`）；Phase 1 W3 开启 `bundled-aec3` 时同步从 `MonitorSwitch.vcxproj` 移除 `<ClCompile Include="..\third_party\webrtc_aec3\src\midisplay_aec3.cc" />`；
  - 独立原生单元测试 `.vcxproj`（如 `windows/tests/*.vcxproj`）若链接 `midisplay_core.lib`，须统一对齐 `<RuntimeLibrary>MultiThreadedDLL</RuntimeLibrary>`（`/MD`）；`Debug|x64` 构建直接链接 `midisplay_core.lib`（Release `/MD` 编译，跨 C ABI 边界严格遵循「谁分配谁释放」不跨 CRT 共享堆）并追加 `/NODEFAULTLIB:msvcrt.lib` 消除 `/MDd` 下 `msvcrtd.lib` 与 `msvcrt.lib` 的 `LNK4098` 警告。
- **`.github/workflows/release-windows.yml` 与 `windows/build.ps1` 集成**：
  - 在 `build` job（`windows-2022`）的 `Setup MSBuild` 之前新增两步标准缓存 Action（**精确锁定 `1.81.0` 对齐 `core-rs/rust-toolchain.toml`**）：
    ```yaml
    - uses: dtolnay/rust-toolchain@master
      with:
        toolchain: "1.81.0"
        targets: x86_64-pc-windows-msvc
    - uses: Swatinem/rust-cache@v2
      with:
        workspaces: core-rs -> target
    ```
  - `windows/build.ps1` 在调用 `msbuild MonitorSwitch.vcxproj` 前通过 `Push-Location (Join-Path $PSScriptRoot "..\core-rs"); try { cargo build -p midisplay-ffi-c --release --target x86_64-pc-windows-msvc } finally { Pop-Location }` 执行构建（确保 `rust-toolchain.toml` 与 `.cargo/config.toml` 被向上查找命中）；`release-windows.yml` 的 `paths` 触发过滤列表同步增补 `'core-rs/**'`。

#### 7.3.2 `MiDisplayInputService.exe` 最小特权安全边界红线

`windows/service/MiDisplayInputService.vcxproj` 编译出的特权服务进程以 `LocalSystem` 运行，并在会话内拉起 `TokenUIAccess = 1` 的 `InputHelperRuntime` 穿透 UAC 与 `Winlogon` 安全桌面。架构硬约束：
- **`core-rs` 仅静态链接进普通用户态托盘进程 `MiDisplay.exe`，严禁链接进 `MiDisplayInputService.exe`**；
- `MiDisplayInputService.exe` 保持 **零网络套接字、零加密/协议解析、极小代码面**，继续通过既有的单机命名管道 `\\.\pipe\MiDisplayInputService_S<sessionId>` 与显式小端 20 字节 `"MIDS"`（`0x5344494D`）二进制协议，仅承担两项受限原语：① 接收来自 `MiDisplay.exe` 的 `InjectBatch` 在目标桌面执行 `SendInput`；② 回传 `HookEventBatch` 与 `DesktopChanged`（`Default | Winlogon | ScreenSaver`）信号给 `MiDisplay.exe` 内的 Rust `midisplay-synergy` 引擎。

#### 7.3.3 Windows Defender 零误报卫生与托盘 `< 15 MiB` 内存预算

- **Defender 零误报清单**：`core-rs` 全工作区禁止调用 `std::process::Command` 拉起任何子进程（严禁 `cmd.exe` / `powershell.exe` / `netsh.exe` / `schtasks.exe` / `sc.exe`）；网络与加密 100% 纯 Rust / WinSock2 / CNG `bcrypt.lib`；不释放任何临时 `.dll`/`.exe` 到 `%TEMP%`；防火墙规则继续仅在 Windows 薄壳使用 COM `INetFwPolicy2`。
- **常驻托盘进程私有工作集预算（对齐 `windows/tests/TrayMemory.ps1` `< 15 MiB` 红线）**：

| 内存组成项（`MiDisplay.exe` 空闲常驻托盘态） | 预算上限 | 工程保障手段 |
|---|---:|---|
| Win32 基础进程 + CRT + 系统 DLL 私有页 | `4.8 MiB` | `TrayMemory.ps1` 强制校验严禁加载 `Microsoft.UI.Xaml.dll` / `d3d11.dll` |
| 现有 Windows 薄壳（托盘/BLE/DDC/热键/管道） | `4.2 MiB` | 移除 C++ 重复协议/音频/KVM 状态机后反而净减 ~1.5 MiB |
| `midisplay_core.lib` 静态代码页私有开销 + Rust `std` | `1.2 MiB` | `opt-level = 3`（仅 `midisplay-synergy` 非热路径 per-package `"s"`）+ `lto = "thin"` + `strip = "debuginfo"`（对齐 §2.1） |
| `midisplay-runtime` 线程池（`<= 3` 线程）与状态堆 | `1.8 MiB` | 音频 RingBuffer 与文件传输 Slab 采用 **按需懒分配（Lazy Alloc）**，空闲态为 `0 B` |
| 安全余量 | `1.0 MiB` | 合计常驻私有工作集 **`<= 13.0 MiB`**，较 `15.0 MiB` CI 硬门禁留出 `2.0 MiB` 缓冲 |

---

### 7.4 Linux（Wayland / X11 + PipeWire）原生薄壳适配蓝图

Linux 薄壳直接静态链接 `libmidisplay_core.a`（`x86_64-unknown-linux-gnu` / `aarch64-unknown-linux-gnu`），以单一轻量守护进程 + GTK4/Qt6 托盘 UI 接入，彻底拥抱现代 Wayland 桌面生态同时保留 X11 兼容：

| 平台能力域 | Wayland 现代首选方案 | X11 兼容回退方案 | 映射能力位 (`CapabilityFlags`) |
|---|---|---|---|
| **键鼠捕获与注入** | `xdg-desktop-portal` `InputCapture` + `RemoteDesktop` Session 握手获取 `libei` / `liboeffis` EIS 描述符，零 Root 权限原生穿透 GNOME/KDE/Hyprland | `XInput2` RawMotion + `XTest` 合成注入 | `CAP_INPUT_CAPTURE`、`CAP_INPUT_INJECT` |
| **系统音频与定向渲染** | `PipeWire` 原生图节点：按应用流创建 loopback sink 采集并支持 `MuteLocal`（精准满足 Sync Playout），通过 `pw_stream_get_time_n` 读取微秒级端到端硬件输出延迟 | PulseAudio 兼容层（自动标记无精确硬件延迟校正） | `CAP_SYS_AUDIO_CAPTURE`、`CAP_SYS_AUDIO_LOCAL_MUTE`、`CAP_AUDIO_DIRECTED_RENDER`、`CAP_VIRTUAL_MIC_INJECT` |
| **剪贴板与跨屏拖拽** | `zwlr_data_control_manager_v1` / `ext-data-control-v1`（`wl-clipboard` 同源协议）+ `xdg-activation` 拖拽传递 | `XFixes` SelectionNotify + `XDND` | `CAP_CLIPBOARD_TEXT_IMAGE`、`CAP_FILE_PULL_STREAM`、`CAP_CROSS_SCREEN_DRAG` |
| **物理拓扑与 DDC/CI** | `xdg-output` / DRM `EDID` 解析物理毫米尺寸；`/dev/i2c-*`（`i2c` 用户组 udev 规则）直发 DDC/CI VCP `0x60/0x62/0x8D` | `XRandR 1.5` Monitor 物理 mm + `/dev/i2c-*` | `CAP_DISPLAY_TOPOLOGY_MM`、`CAP_DDC_CI_RELAY` |

---

### 7.5 鸿蒙（HarmonyOS NEXT / OpenHarmony）原生薄壳适配蓝图

#### 7.5.1 OHOS 交叉编译链路与 `midisplay-ffi-ohos` NAPI 桥接

- **Rust 交叉编译配置**：利用 OpenHarmony SDK 内置 LLVM Clang，在 `core-rs/.cargo/config.toml` 配置目标 `aarch64-unknown-linux-ohos`（真机）与 `x86_64-unknown-linux-ohos`（模拟器）：
  ```toml
  [target.aarch64-unknown-linux-ohos]
  linker = "aarch64-unknown-linux-ohos-clang"
  ar     = "llvm-ar"
  rustflags = ["-C", "link-arg=--target=aarch64-linux-ohos", "-C", "link-arg=-Wl,--as-needed"]
  ```
  因 `core-rs` 全链路纯 Rust（`midisplay-crypto` 零 OpenSSL、零 `ring` 汇编），可直接零补丁编译通过 `aarch64-unknown-linux-ohos`。
- **`midisplay-ffi-ohos` 封装层**：基于 `ohos-rs`（`napi-ohos` + `napi-derive-ohos`）导出轻量原生模块 `libmidisplay_ohos.so` 给 ArkTS / ArkUI：
  - Control Plane：通过 `ThreadsafeFunction` 将 `MdCoreSnapshotPod` / 差量 JSON 推送至 ArkTS `@ObservedV2` 状态模型，批量二进制数据经零拷贝共享 `ArrayBuffer` 交换，ArkTS 通过异步 Promise 投递 `MdIntent`；
  - Audio Data Plane：**绝不经过 ArkTS JS 线程**，由原生 C++/Rust `OHAudio`（`OH_AudioCapturer` / `OH_AudioRenderer`）实时回调直接读写 `MdAudioCaptureRing` 与 `MdAudioRenderContext`，通过 `OH_AudioRenderer_GetTimestamp` 采集精准硬件播放延迟融入全网 Sync Playout 时间轴。

#### 7.5.2 鸿蒙三级设备形态能力矩阵与后台合规

| 鸿蒙设备形态 | 核心产品定位 | 默认开启 `CapabilityFlags` 范围 | 系统 API 与合规约束 |
|---|---|---|---|
| **鸿蒙 PC / 2-in-1** | 全功能对等桌面节点（KVM + 零回声同播 + 剪贴板 + 拖拽互传） | 除 `CAP_INPUT_ELEVATED_DESKTOP` 外几乎全开（含 `CAP_SYNC_PLAYOUT_V3`） | 申请输入监听/注入系统权限（若无注入权限优雅降级为单向跨出/音频+剪贴板+文件节点） |
| **鸿蒙平板（Pad）** | 无线低延迟同步立体声音箱 + 剪贴板/文件一拖即传 + 触控板协同 | `CAP_AUDIO_DIRECTED_RENDER`、`CAP_SYNC_PLAYOUT_V3`、`CAP_CLIPBOARD_TEXT_IMAGE`、`CAP_FILE_PULL_STREAM` | `OHAudio` 低延迟渲染模式（`AUDIOSTREAM_LATENCY_MODE_FAST`）+ 分布式剪贴板 `pasteboard` + 沙箱 `fileUri` 持久化授权 |
| **鸿蒙手机（Phone）** | 随身低延迟无线耳机接收端（配对 TWS 耳机自动同步校准）+ 跨端剪贴板/文件闪传 | `CAP_AUDIO_DIRECTED_RENDER`、`CAP_SYNC_PLAYOUT_V3`、`CAP_CLIPBOARD_TEXT_IMAGE`、`CAP_FILE_PULL_STREAM` | 必须向 `BackgroundTasksKit` 申请合规长时任务 `CONTINUOUS_TASK`（`AUDIO_PLAYBACK` / `DATA_TRANSFER`），音频流启用蓝牙路由延迟探测并支持用户毫秒微调偏移保存 |

---

## 8. 内存虚拟多机测试体系与分阶段迁移路线图（含可执行 Wave 规划）

### 8.1 纯 Rust 确定性虚拟多机网络与声学仿真框架（`midisplay-sim`）

现网双端跨机协同的痛点之一是回归测试高度依赖两台真机开机联网、人肉移动鼠标与听觉辨别回声。`core-rs/crates/midisplay-sim` 利用 `midisplay-net` 的抽象 `TransportIo` Trait 与 `midisplay-clock` 的抽象时间源，在**单进程纯内存中构建确定性离散事件仿真器**，无需任何真实网卡、声卡或 OS 窗口：

- **`SimClock`（虚拟单调微秒时钟）**：支持为每个虚拟节点独立注入初始偏移（如 `±3,600 s`）、恒定晶振频偏（`±100 ppm`）及正弦温度漂移曲线，时间按确定性事件队列步进（可 1000x 加速模拟 1 小时稳态运行）。
- **`SimSwitch`（虚拟多节点交换机）**：模拟 $N = 2..4$ 台主机间的虚拟链路拓扑（有线 1GbE、2.5GbE、雷电网桥、Wi-Fi 5/6、以及 macOS 臭名昭著的 `awdl0` 每 `1000 ms` 周期性注入 `45 ms` 信道扫描冻结尖峰）；支持按固定 PRNG 种子可复现地注入任意 RTT 分布、Gilbert-Elliott 突发丢包模型、UDP 乱序与网线热插拔瞬断。
- **`SimDacSink`（虚拟声学输出终端）**：为每个节点挂载带精确硬件延迟的虚拟 DAC（例：节点 A 本机扬声器 `10 ms`、节点 B 外接显示器音箱 `25 ms`、节点 C 蓝牙耳机 `180 ms`），在虚拟全局参考物理时间轴上精确采样输出波形互相关峰，定量计算真实声学相位差（µs）。

单机执行 `cargo test --workspace` 在 **`< 3 秒`** 内完成以下 **8 大自动化确定性混沌测试套件**：

| 套件编号 | 仿真场景与注入故障 | 核心自动化断言红线 |
|---|---|---|
| `SIM-01` | **3 节点晶振漂移收敛**：节点 A(`0 ppm`)、B(`+85 ppm`)、C(`-95 ppm`) 连续模拟 30 分钟，中途令 Reference Leader 掉线 | 时钟对齐误差 P99 `< 350 µs`；Leader 切换瞬间相位跳变 `= 0 µs`（零阶跃平滑交接） |
| `SIM-02` | **多端同播声学零回声对齐**：本机 `10 ms` + 有线远端 `25 ms` + 蓝牙 `180 ms` 同时播放 1kHz 脉冲导频，中途动态增删接收端 | 同播稳态波形到达物理声学时间差 **`<= ±1.2 ms`**（有线）/ **`<= ±2.0 ms`**（含蓝牙）；Solo↔Multi 切换无削波爆音（相邻样本跳变 `< -60 dBFS`） |
| `SIM-03` | **`awdl0` 45 ms 周期尖峰与 5% 突发丢包**：Wi-Fi 链路每 1000 ms 冻结 45 ms，持续播放立体声并触发 PI-ASRC | Phase 1：音频零永久失步，欠载率 `< 0.1%`，欠载自动微淡出；Phase 1.5（`bundled-opus`）：Opus 5ms CELT + `REDUNDANT_PREV` 自适应切档后吞吐下降 `>= 73%` 且单包丢包 100% 恢复 |
| `SIM-04` | **3 节点 Symmetric KVM 双鼠竞态 + 双键盘共活跃**：两鼠标在 RTT 眩光期内同时起手 + 拖拽冻结 + 双键盘同 1ms 敲击 500 键 | 任意节点最终焦点与按键序列 100% 比特级一致；拖拽期间非持锁鼠吞并率 `100%`；断连 `1500 ms` 后零粘滞残留键 |
| `SIM-05` | **千兆多流 DRR 公平性与断点续传**：同时传输 1 个 `2 GB` 不可压缩视频 + 500 个源码小文件 + 剪贴板 PNG，中途断网 2 秒 | 剪贴板 PNG `P0` 完成延迟 `< 120 ms`；`lz4_flex` 正确跳过视频并压缩源码 `> 2.5x`；快恢后续传重传字节 `= 0`；BLAKE3 校验 100% 通过 |
| `SIM-06` | **跨系统恶意路径与并发覆写攻击**：注入 `../evil`、`C:\Windows\foo`、`CON.txt`、NUL 字节及 4 并发同名文件落盘 | 全部非法路径 100% 拒收；4 并发同名文件产出 `a.txt` + `a (1)..(3).txt`，零覆写、零目录逃逸 |
| `SIM-07` | **M4 跨机 DDC 中继与防无头断连混沌**：模拟 Clamshell 仅剩单屏、双通道同时掉线 16 秒、900 ms 内源反复横跳 | 防抖窗内零误断；最后一块可见屏断开次数 `= 0`；掉线 `15,000 ms` 精确触发 `OfflineSafetyTimeout` 逃生重连 |
| `SIM-08` | **Phase 5 AI Agent 1 ms 人类硬抢占与敏感边界挂起**：Agent 以 50Hz 注入点击期间，人类微动 1px / 触发 `DesktopChanged(Winlogon)` | 人类事件到达后 **`< 1 ms`** 吊销租约并仅清理 Agent 按键（保留人类当前按住的 `Shift`）；`Winlogon` 立即冻结并落盘可校验 BLAKE3 哈希链审计日志 |

---

### 8.2 分阶段渐进迁移路线图（Phase 0 ~ Phase 6，严禁大爆炸停产）

为确保 macOS 与 Windows 双端在任何提交点都可独立发版、且与正在进行的 UI 重构零阻塞，迁移严格分为 **Phase 0 → Phase 1 → Phase 1.5 → Phase 2 → Phase 3 → Phase 4** 实施阶段及 **Phase 5 / Phase 6** 远期预留扩展阶段，每个阶段均拆解为严格写集互斥（$W_i \cap W_j = \emptyset$）的 Herdr Wave，并受持久化特性开关（Feature Flag）保护实现**秒级灰度回退**（注：跨平台共享工程文件如 `windows/MonitorSwitch.vcxproj` 在同一 Wave 内严格仅分配给唯一 Windows Worker 独占修改，绝不跨 Worker 撞车）。

#### Phase 0：Workspace 全量骨架、C ABI 冒烟与双端构建签名闭环（约 1 周）

- **目标**：搭建 `core-rs/` 全部 10 个 workspace member 最小可编译骨架（其中 `midisplay-clock` 先落地 §4.4 冻结接口桩以解除后续并行编译依赖）、根工具链/审查配置（`rust-toolchain.toml`、`deny.toml`、`cbindgen.toml`、`.cargo/config.toml`）、`midisplay-ffi-c` Hello-World 与双端静态链接流水线。
- **阶段量化门槛**：macOS `codesign -dr -` 零 `cdhash`；Windows `TrayMemory.ps1` `< 15 MiB`（目标 `<= 13.0 MiB`）；空壳静态库体积增量 `<= 450 KiB`。
- **灰度与回退策略**：特性开关 `UseRustCoreBootstrap` 默认 `false`，仅在测试套件中调用 `md_core_create` / `md_core_destroy` 探针，生产逻辑 0 变更，回退成本为 0。

| Wave | Worker Slug | 模型层级 | 严格互斥独占写集 $W_i$ | 强制最小验证命令 |
|---|---|---|---|---|
| W1 | `p0-workspace-abi` | `L2-W` | `core-rs/**`（含 `Cargo.toml`, `rust-toolchain.toml`, `deny.toml`, `cbindgen.toml`, `.cargo/config.toml`, 全部 10 个 crate 骨架与 `include/**`） | `(cd core-rs && cargo test --workspace) 2>&1 \| tail -n 50` |
| W2 | `p0-macos-build-sign` | `L2-W` | `scripts/build-rust-core-macos.sh`, `build.sh`, `test.sh`, `macos/Tests/RustCoreSmokeTests.swift` | `./test.sh && ./build.sh && codesign --verify --deep --strict build/MiDisplay.app && codesign -dr - build/MiDisplay.app 2>&1 \| tail -n 50` |
| W2 | `p0-windows-msvc-ci` | `L2-W` | `windows/MonitorSwitch.vcxproj`, `windows/build.ps1`, `.github/workflows/release-windows.yml`, `windows/tests/RustCoreSmokeTests.cpp` | `(cd core-rs && cargo check -p midisplay-ffi-c --target x86_64-pc-windows-msvc) 2>&1 \| tail -n 50` |

#### Phase 1：M1 最小加密会话 + M2 统一时钟 + **M7 零回声同步音频引擎（无损 `PCM16LE`）优先上线**（约 2.5 周）

- **目标**：直击用户最痛的「多设备同播回声」痛点！在 Phase 0 已冻结 `midisplay-clock` Trait 桩之上并行交付 `midisplay-crypto` + `midisplay-clock` 完整实现及 `midisplay-audio`（`MDA2` PTS 同步播放、无损 `PCM16LE` 5ms 帧、`LocalSyncDelayLine`、三区 `PiAsrcV2`、`bundled-aec3` 统一封装；**本阶段严格不引入 Opus 依赖**，快速收敛上线），在 W3 原子开启 `bundled-aec3` 并在双端切入薄音频适配器。
- **阶段量化门槛**：`SIM-01..03`（PCM16LE 基线）全绿；双端同播声学偏差 `<= ±2.0 ms`（有线 `<= ±1.2 ms`）；RT 回调 `0` 分配/`0` 锁；Windows 驻留 `< 13.0 MiB`。
- **灰度与回退策略**：持久化开关 `AudioEngineBackend = Legacy | RustSyncV3`（测试期默认 `RustSyncV3`，设置页诊断菜单保留一键切回 `Legacy` 开关并持久化；对 `v2` 旧客户端自动回退 `MDA1` 协议保证跨版本互通）。

| Wave | Worker Slug | 模型层级 | 严格互斥独占写集 $W_i$ | 强制最小验证命令 |
|---|---|---|---|---|
| W1 | `p1-crypto-clock` | `L3-W` | `core-rs/crates/midisplay-crypto/**`, `core-rs/crates/midisplay-clock/**` | `(cd core-rs && cargo test -p midisplay-crypto -p midisplay-clock) 2>&1 \| tail -n 50` |
| W1 | `p1-audio-dsp-sync` | `L3-W` | `core-rs/crates/midisplay-audio/**`（仅 `PCM16LE` + `bundled-aec3`，不含 Opus） | `(cd core-rs && cargo test -p midisplay-audio --features bundled-aec3) 2>&1 \| tail -n 50` |
| W2 | `p1-net-runtime-sim` | `L3-W` | `core-rs/crates/midisplay-net/**`, `core-rs/crates/midisplay-runtime/**`, `core-rs/crates/midisplay-ffi-c/**`, `core-rs/crates/midisplay-sim/**` | `(cd core-rs && cargo test -p midisplay-sim -- sim_01 sim_02 sim_03) 2>&1 \| tail -n 50` |
| W3 | `p1-macos-audio-adapter` | `L2-W` | `scripts/build-rust-core-macos.sh`, `build.sh`, `test.sh`, `macos/Sources/Core/Audio/{RustAudioBridge,CoreAudioDirectedRenderer,AudioUdpMediaEngine,AudioDspPipeline,AcousticEchoCanceller}.swift`, `macos/Sources/App/AudioMixerCoordinator.swift`, `macos/Tests/RustAudioBridgeTests.swift` | `./test.sh && ./build.sh 2>&1 \| tail -n 50` |
| W3 | `p1-win-audio-adapter` | `L2-W` | `windows/build.ps1`, `windows/MonitorSwitch.vcxproj`（移除重复 `midisplay_aec3.cc` ClCompile）, `windows/RustAudioBridge.h`, `windows/{AudioDspPipeline.h,AudioMixerProtocol.h}`, `windows/AudioMixerEngine.{h,cpp}`, `windows/tests/AudioSyncTests.cpp` | `pwsh -File windows/build.ps1 && pwsh -File windows/tests/TrayMemory.ps1 -Executable windows/build/Release/MiDisplay.exe 2>&1 \| tail -n 50` |

#### Phase 1.5：弱网 Wi-Fi 抗丢包增强 — 随仓静态 C `libopus` 5 ms CELT 自适应编码（约 1 周）

- **目标**：在 Phase 1 `PCM16LE + Sync Playout` 稳定上线后，引入随仓裁剪版 BSD-3-Clause 静态 C `libopus`（仅 CELT 5 ms 核，经 `midisplay-audio/build.rs` `cc` 在 `bundled-opus` feature 下静态编译，零外置动态库），置位 `CAP_AUDIO_CODEC_OPUS`（Bit 8）并激活 `REDUNDANT_PREV` 包级前帧冗余，彻底攻克高干扰跨房间 Wi-Fi 丢包场景。
- **阶段量化门槛**：四端目标（`apple-darwin`、`windows-msvc` `/MD`、`linux-gnu`、`aarch64-unknown-linux-ohos`）100% 静态编过；二进制单架构增量 `<= 120 KiB`；`SIM-03` 5% 丢包下吞吐下降 `>= 73%` 且单包丢失 100% 恢复。
- **灰度与回退策略**：开关 `AudioOpusFallbackEnabled = true/false`（关闭或对端未置 Bit 8 时无感锁定 Phase 1 `PCM16LE` 路径）。

| Wave | Worker Slug | 模型层级 | 严格互斥独占写集 $W_i$ | 强制最小验证命令 |
|---|---|---|---|---|
| W1 | `p1_5-bundled-libopus` | `L3-W` | `third_party/libopus/**`, `core-rs/crates/midisplay-audio/**`, `core-rs/crates/midisplay-sim/tests/sim_03_opus.rs` | `(cd core-rs && cargo test -p midisplay-audio -p midisplay-sim --features "bundled-aec3,bundled-opus" -- sim_03) 2>&1 \| tail -n 50` |
| W2 | `p1_5-dual-host-enable` | `L2-W` | `scripts/build-rust-core-macos.sh`, `windows/build.ps1`（默认追加 `bundled-opus` feature） | `./test.sh && ./build.sh && codesign --verify --deep --strict build/MiDisplay.app 2>&1 \| tail -n 50` |

#### Phase 2：M6 剪贴板防回环与千兆/雷电级多流文件引擎替换（约 1.5 周）

- **目标**：将剪贴板 4 层状态机、4 象限拖拽、3 级 DRR 调度、小文件批帧、信用背压、`.midisplay-part` 断点续传、BLAKE3 与 `lz4_flex` 迁入 `midisplay-synergy`，在双端替换旧文件流与剪贴板同步引擎（净删约 `12,000` 行重复代码）。
- **阶段量化门槛**：`SIM-05..06` 全绿；1GbE `>= 112 MB/s`、2.5GbE `>= 275 MB/s`、雷电网桥 `>= 900 MB/s`；闪断续传重传字节 `= 0`。
- **灰度与回退策略**：配置开关 `TransferEngineV3 = true/false`；协商阶段检测对端能力位 `CAP_FILE_PULL_STREAM` 与 `vSelected == 3`，旧版自动降级 `SHA-256` 无压缩模式。

| Wave | Worker Slug | 模型层级 | 严格互斥独占写集 $W_i$ | 强制最小验证命令 |
|---|---|---|---|---|
| W1 | `p2-synergy-clip-file` | `L3-W` | `core-rs/crates/midisplay-synergy/src/{clipboard,file_stream,path_sanitizer}/**`, `core-rs/crates/midisplay-sim/tests/sim_05_06.rs` | `(cd core-rs && cargo test -p midisplay-synergy -p midisplay-sim -- sim_05 sim_06) 2>&1 \| tail -n 50` |
| W2 | `p2-macos-clip-adapter` | `L2-W` | `macos/Sources/Core/Synergy/{RustClipboardFileBridge,ClipboardSyncEngine,FileStreamEngine}.swift`, `macos/Sources/App/ClipboardSyncController.swift`, `macos/Tests/*Clipboard*` | `./test.sh && ./build.sh 2>&1 \| tail -n 50` |
| W2 | `p2-win-clip-adapter` | `L2-W` | `windows/MonitorSwitch.vcxproj`, `windows/RustClipboardFileBridge.h`, `windows/ClipboardSyncProtocol.h`, `windows/ClipboardAndFileSync.{h,cpp}`, `windows/WinDragSessionMonitor.{h,cpp}`, `windows/tests/ClipboardAndFileSyncTests.cpp` | `pwsh -File windows/build.ps1 2>&1 \| tail -n 50` |

#### Phase 3：M3 拓扑接缝 + M4 显示协同 + M5 Symmetric KVM 收口与旧代码清退（约 2.5 周）

- **目标**：完成 `midisplay-display-sync`、`midisplay-synergy` KVM 仲裁与 M1 全量信令接管；在确认 2 个版本稳定后彻底移除双端冗余的 `Peer*` / `SoftKvm*` / `AudioDsp*` / `PortHostSync` / `OffHostDisconnect` 旧实现（累计清退 `~89,600` 行双端重复逻辑），并预埋 Phase 5 `ActorKind` 与 `active_agent_session` 零开销插槽。
- **阶段量化门槛**：`SIM-04, SIM-07, SIM-08` 全绿；有线 1000Hz KVM P99 `< 1.5 ms`；清退后应用总体积较迁移前持平或负增长。
- **灰度与回退策略**：开关 `KvmEngineBackend = Legacy | RustCoreV3` 保护 1 个完整 Release 周期；保留 `MiDisplayInputService.exe` 原封不动，Windows 托盘仅切换 `InputServiceClient` 的回调宿主为 `md_kvm_on_local_hid_event`。

| Wave | Worker Slug | 模型层级 | 严格互斥独占写集 $W_i$ | 强制最小验证命令 |
|---|---|---|---|---|
| W1 | `p3-display-sync-m3m4` | `L2-W` | `core-rs/crates/midisplay-display-sync/**`, `core-rs/crates/midisplay-sim/tests/sim_07.rs` | `(cd core-rs && cargo test -p midisplay-display-sync -p midisplay-sim -- sim_07) 2>&1 \| tail -n 50` |
| W1 | `p3-kvm-agent-slot-m5` | `L3-W` | `core-rs/crates/midisplay-synergy/src/kvm/**`, `core-rs/crates/midisplay-runtime/src/agent_gate.rs`, `core-rs/crates/midisplay-sim/tests/sim_04_08.rs` | `(cd core-rs && cargo test -p midisplay-synergy -p midisplay-sim -- sim_04 sim_08) 2>&1 \| tail -n 50` |
| W2 | `p3-macos-kvm-cleanup` | `L2-W` | `macos/Sources/Core/{Peer,Synergy,PortHostSync.swift,OffHostDisconnectPolicy.swift}`, `macos/Sources/App/{PeerLinkController,SoftKvmController,ScreenCalibrationController}.swift`, `macos/Tests/*` | `./test.sh && ./build.sh && codesign --verify --deep --strict build/MiDisplay.app 2>&1 \| tail -n 50` |
| W2 | `p3-win-kvm-cleanup` | `L2-W` | `windows/MonitorSwitch.vcxproj`, `windows/{Peer*,SoftKvm*,LocalSeamWarp.h,PortHostSync.h,OffHostDisconnect.h,HidKeyMap.h,TrayHost.cpp}`, `windows/tests/{PeerTests,SoftKvmTests,OffHostDisconnectTests}.cpp` | `pwsh -File windows/build.ps1 && pwsh -File windows/tests/TrayMemory.ps1 -Executable windows/build/Release/MiDisplay.exe 2>&1 \| tail -n 50` |
| W3 | `p3-final-audit-gate` | `L4-W` | *(只读审计快照，零仓库写集)* 交叉核验双端清退后 `0` 残留旧协议引用、ABI 冻结一致性与全套 SLA | `(cd core-rs && cargo test --workspace) 2>&1 \| tail -n 50` |

#### Phase 4：Linux 与鸿蒙首版薄壳接入及 Windows ARM64 扩展里程碑（约 3 周）

- **目标**：验证「一次内核、四端复用」战略落地——交付 Linux（Wayland `libei` + PipeWire + `/dev/i2c-*`）、鸿蒙（`midisplay-ffi-ohos` NAPI + `OHAudio` 无线同步音箱/剪贴板/文件闪传）首版薄壳及 `MonitorSwitch.vcxproj` `ARM64` 构建配置。
- **阶段量化门槛**：`aarch64-unknown-linux-ohos` 与 `x86_64-unknown-linux-gnu` 100% 零补丁编译；四端异构组网 `SIM-02` + 真机多端音频同步误差 `<= ±2.0 ms`。
- **灰度与回退策略**：新增独立平台目录 `linux/` 与 `ohos/`，对现有 macOS / Windows `x64` 发版流水线零侵入。

| Wave | Worker Slug | 模型层级 | 严格互斥独占写集 $W_i$ | 强制最小验证命令 |
|---|---|---|---|---|
| W1 | `p4-linux-shell` | `L2-W` | `linux/**`, `.github/workflows/linux-ci.yml` | `(cd linux && cargo test) 2>&1 \| tail -n 50` |
| W1 | `p4-ohos-napi-shell` | `L3-W` | `core-rs/Cargo.toml`（激活 `midisplay-ffi-ohos`）, `core-rs/crates/midisplay-ffi-ohos/**`, `ohos/**` | `(cd core-rs && cargo check -p midisplay-ffi-ohos --target aarch64-unknown-linux-ohos) 2>&1 \| tail -n 50` |

#### Phase 5（远期预留扩展，当前未排期）：跨设备 AI Agent Computer Use 激活

- **目标**：在不改动 Phase 0–3 已冻结线协议与 C ABI 的前提下，启用独立可选进程 `midisplay-mcp` 与四端截屏/无障碍控件树薄壳回调（详述见第 9 章）。
- **阶段量化门槛**：`SIM-08` 全绿；本机物理输入硬中断抢占 `< 1.0 ms`；Keyed-BLAKE3 审计链校验率 `100%`；未启动 `midisplay-mcp` 时主进程额外内存 `= 0 B`。
- **灰度与回退策略**：每台设备 `AgentAuthLevel` 出厂强制锁定 `Off (0)`，用户随时可在本地一键切回 `Off` 物理切断一切 AI 观测与控制。

| Wave | Worker Slug | 模型层级 | 严格互斥独占写集 $W_i$ | 强制最小验证命令 |
|---|---|---|---|---|
| W1 | `p5-mcp-bridge` | `L3-W` | `core-rs/Cargo.toml`, `core-rs/crates/midisplay-mcp/**`, `core-rs/crates/midisplay-runtime/src/agent_ipc.rs` | `(cd core-rs && cargo test -p midisplay-mcp -p midisplay-sim -- sim_08) 2>&1 \| tail -n 50` |
| W2 | `p5-agent-shell-overlay` | `L2-W` | `macos/Sources/App/CursorPortalOverlay.swift`, `windows/CursorPortalOverlay.{h,cpp}`（接入 `active_agent_session` 单色提示与截屏/UIA 回调） | `./test.sh && pwsh -File windows/build.ps1 2>&1 \| tail -n 50` |

#### Phase 6（远期预留扩展，当前未排期）：窗口跨端拖拽投送（Window Teleport）

- **目标**：复用已冻结的 `CapabilityFlags` Bit 16（`CAP_WINDOW_TELEPORT_RESERVED`）、单端口 `UDP 49530` `"MDV1"` 低延迟分片帧协议、M3 接缝拖拽手势与 M5 焦点/输入反向代理，实现将本机单个活跃应用窗口直接拖拽跨过屏幕接缝投送至对端桌面独立代理窗口渲染交互（详述见 §9.5）。
- **灰度与回退策略**：默认关闭（Bit 16 = `0`），不新增任何防火墙端口，对 Phase 0–5 零侵入。

---

### 8.3 全链路量化验收指标红线（Quantitative SLA Matrix）

| 验收维度 | 适用 Phase | 指标项 | 强制验收红线（SLA） | 验证手段 |
|---|:-:|---|---:|---|
| **M7 声学同步** | Phase 1+ | 多端同播声学相位差（有线 / 含蓝牙） | 有线 P99 **`<= ±1.2 ms`**；全场景 **`<= ±2.0 ms`** | `SIM-02` 波形互相关 + 实机双麦录音峰值差 |
| **M7 独播延迟** | Phase 1+ | 单端本机直通 / 单远端有线独播延迟 | 本机直通 **`0.0 ms`** 额外延迟；单远端有线 **`< 24 ms`** | `SIM-02` 阶跃响应 + 实机环回测量 |
| **M7 RT 线程安全** | Phase 1+ | CoreAudio / WASAPI 回调堆分配与锁争用 | **`0` 次堆分配、`0` 次互斥锁、`0` 次 syscall** | `assert_no_alloc` 仪器化单测 + `Instruments/ETW` 采样 |
| **M6 文件吞吐** | Phase 2+ | 1GbE / 2.5GbE / Thunderbolt Bridge 稳态写盘吞吐 | 1GbE **`>= 112 MB/s`**；2.5GbE **`>= 275 MB/s`**；雷电网桥 **`>= 900 MB/s`** | `SIM-05` + 双机 NVMe 实测（不可压缩大文件） |
| **M5 极速 KVM** | Phase 3+ | 有线 1000Hz 键鼠端到端事件投递延迟 | P50 `< 0.8 ms`、P99 **`< 1.5 ms`** | `SIM-04` + 双机有线时间戳打点 |
| **Windows 内存** | Phase 0–5 | `MiDisplay.exe` 托盘空闲常驻私有工作集 | 目标 **`<= 13.0 MiB`**（CI 硬门禁 **`< 15.0 MiB`**） | CI 自动运行 `windows/tests/TrayMemory.ps1` |
| **二进制体积** | Phase 0–3 | 迁移后应用包净体积增量 | 单阶段过渡增量 **`<= 1.5 ~ 2.0 MiB`**；Phase 3 清退旧代码后总体积 **持平或负增长** | `du -sh build/MiDisplay.app` & `MiDisplay.exe` 体积门禁 |
| **macOS 签名合规** | Phase 0–5 | `$0` 免费稳定签名验证 | `codesign --verify --deep --strict` 通过且 `codesign -dr -` **0 处 `cdhash`** | `build.sh` 自动签名门禁断言 |
| **Phase 5 AI 安全** | Phase 5 | 本机人类物理输入硬中断抢占延迟 | 本机物理事件入核后 **`< 1.0 ms`**（远端人类事件 `≤ 单向时延 + 1.0 ms`） | `SIM-08` + 哈希链审计 100% 校验 |

---

### 8.4 核心架构决策记录（ADR-01 ~ ADR-08，全部已获用户正式批准 Approved）与工程风险缓解矩阵

| ADR 编号 | 决策状态 | 核心架构决策 | 备选方案与否决原因 | 关键工程风险与缓解策略 |
|---|:-:|---|---|---|
| **ADR-01** | **已获用户正式批准（Approved）** | 静态库（`libmidisplay_core.a` / `midisplay_core.lib`）内嵌主可执行文件，零外置 `.dylib`/`.dll` | 动态库分发（破坏 macOS `$0` 单包无嵌套库签名简洁性，增加 Windows Defender 侧载误报风险） | 风险：增量链接耗时略增；缓解：统一采用 `lto = "thin"` + `codegen-units = 1`（对齐 §2.1）兼顾优化与编译速度 |
| **ADR-02** | **已获用户正式批准（Approved）** | 100% 纯 Rust 密码学栈（`x25519-dalek` / `chacha20poly1305` / `blake3`），严禁 OpenSSL 与 `ring`；音频编解码 Phase 1 纯 `PCM16LE`、Phase 1.5 随仓静态 C `libopus` 5ms CELT | `openssl-sys` / `ring` / 动态 `opus-sys`（交叉编译 `aarch64-unknown-linux-ohos` 与 MSVC `/MD` 工具链摩擦极高且破坏单二进制签名） | 风险：纯 Rust 吞吐担忧；缓解：`chacha20poly1305` + `blake3` 均支持 NEON/AVX2 SIMD（OHOS 走 `pure`），吞吐超 `1.5 GB/s` |
| **ADR-03** | **已获用户正式批准（Approved）** | Windows 保持动态 CRT `/MD`（`MultiThreadedDLL`），严禁 Rust `+crt-static` | 强制全工程切 `/MT`（与 WinUI 3 `Microsoft.WindowsAppSDK.WinUI` 自包含组件冲突） | 风险：测试工程 CRT 不一致；缓解：所有链接 `midisplay_core.lib` 的 `.vcxproj` 统一校验 `/MD` |
| **ADR-04** | **已获用户正式批准（Approved）** | `core-rs` 严禁链接进特权 `MiDisplayInputService.exe`，保持命名管道隔离 | 将 KVM 引擎下沉进 `LocalSystem` 服务（急剧扩大特权进程网络攻击面并触发杀软拦截） | 风险：管道 IPC 增加 ~80 µs；缓解：维持现有 20B LE `"MIDS"` 批帧协议，1000Hz 下开销 `< 0.1 ms` |
| **ADR-05** | **已获用户正式批准（Approved）** | 保留现有 4 端口（UDP 49527 / TCP 49528-49529 / 单端口复用 UDP 49530：`MDA1`/`MDA2`/`MDK1`/`MDV1`）并走 `MDH2`→`MDF3` 平滑协商 | 一步切换至全新 QUIC 单端口（破坏现网防火墙规则，失去与旧版本双端灰度兼容能力） | 风险：TCP BULK 队头阻塞；缓解：`TCP 49529` 应用层 3 级 `P0>P1>P2` DRR + `UDP 49530` 单端口多魔数独立实时通道 |
| **ADR-06** | **已获用户正式批准（Approved）** | 音频采用「Solo 0ms 直通 ↔ Multi-Sink 全局时间轴 Sync Playout」动态切换 | 永久固定高延迟缓冲（破坏单机/单远端看视频口型与游戏音画同步体验） | 风险：增删设备瞬间爆音；缓解：`LocalSyncDelayLine` 80 ms（策略 B）/ 5 ms（Zone C）等功率余弦交叉淡化平滑过渡 |
| **ADR-07** | **已获用户正式批准（Approved）** | Control Plane 采用不可变 `MdCoreSnapshotPod` + 单向 `MdIntent` CQRS 解耦 | 暴露细粒度 C++ / Swift 双向对象句柄回调（与并行中的 WinUI 3 / SwiftUI 重构强耦合冲突） | 风险：大列表频繁序列化；缓解：高频摘要走零分配 `POD`，复杂明细按 `since_gen` 懒拉取 JSON |
| **ADR-08** | **已获用户正式批准（Approved）** | Phase 5 AI Agent 桥接器做独立可选进程 `midisplay-mcp`，出厂授权 `AgentAuthLevel::Off` | 直接在 `MiDisplay.exe` 内嵌 HTTP/MCP Server（触发 Defender 远控启发式误报且常驻涨内存） | 风险：未来二次改架构；缓解：Phase 0-3 一次性在协议与快照预留 4 大零开销插槽（详见第 9 章） |

---

## 9. 远期预留扩展 — 跨设备 AI Agent Computer Use（Phase 5）与窗口跨端拖拽（Phase 6）

本项目的近期重心（Phase 0–4）聚焦于零回声同步音频、极速对等键鼠与高速文件协同。为确保未来演进至 **跨设备 AI Agent Computer Use**（例如用户在 Mac 上运行 Claude / AGY，经用户授权后安全操控旁边 Windows PC 执行编译、测试或 GUI 自动化操作）时无需对协议、状态机或 C ABI 动大手术，我们在 `midisplay-proto`、`midisplay-synergy`、`midisplay-runtime` 与 `midisplay-ffi-c` 中一次性定型以下 **4 大零侵入预留插槽**。在 Phase 0–4 期间，这些插槽处于编译期轻量化/运行期零开销休眠状态（人类流量默认 `actor_kind = 0`、零额外线程、零额外内存）。

### 9.1 插槽一：操控者身份模型与人类 1 ms 绝对优先硬抢占仲裁（`ActorKind::Human > ActorKind::AiAgent`）

#### 9.1.1 精确 Rust 类型定义与零开销线编码

在 `midisplay-proto` 与 `midisplay-synergy` 中，所有键鼠事件与焦点租约从第一天起原生携带 `ActorKind` 与 `ActorId`：

```rust
#[repr(u8)]
#[derive(Copy, Clone, Eq, PartialEq, Ord, PartialOrd, Debug)]
pub enum ActorKind {
    Human = 0,    // 物理人类操控者，四维全序键第一分量恒为 0（绝对最高优先级）
    AiAgent = 1,  // 受控 AI Agent 虚拟操控者，第一分量恒为 1（任何情况下让位于人类）
}

#[derive(Copy, Clone, Eq, PartialEq, Hash, Debug)]
pub struct ActorId {
    pub kind: ActorKind,
    pub short_id: u64,        // Human 恒为 0；AiAgent 为本地鉴权会话签发的单调非零 ID
    pub label: [u8; 32],      // UTF-8 截断短名（如 "Claude Desktop" / "Antigravity"）
}

#[derive(Clone, Debug)]
pub struct AgentControlLease {
    pub lease_id: u64,
    pub actor: ActorId,
    pub source_host_id: PeerHostId,       // 发起操控的宿主机
    pub target_host_id: PeerHostId,       // 被操控的目标主机
    pub target_display_key: String,       // 绑定的目标屏幕（支持未来虚拟屏隔离）
    pub state: AgentSessionState,         // Idle | ObserveOnly | Active | PausedByHuman | AwaitingConfirm
    pub expires_mono_us: i64,             // 短租约心跳超时（默认 5,000 ms 未续租自动释放）
    pub action_count: u32,
}
```

- **线格式零开销**：在 `0x32` KVM 输入帧头部的保留标志位中，仅占用 `1 bit` 标志 `FLAG_HAS_ACTOR_EXT`；Phase 0–4 全部人类物理流量该位为 `0`，**不增加任何 1 字节额外线载荷**；仅当 `ActorKind::AiAgent` 流量存在时追加 8 字节 `actor_id_short`。

#### 9.1.2 人类 `< 1 ms` 绝对优先硬抢占状态机

**安全铁律**：AI Agent 永远不得与人类争抢鼠标或键盘。当任意节点处于 `AgentActive` 态时，只要目标端或发起端捕获到**任何一条未携带 `"MIDS"` 自注入标记的真实物理鼠标微动（`>= 1 px`）、任意物理按键或 `3×Esc`**，`midisplay-synergy` 内核在**本机物理事件入核后 `< 1 ms`**（远端物理事件为 `≤ 网络单向时延 + 1 ms`）内原子执行以下动作：
1. 立即吊销当前 `AgentControlLease` 的注入令牌并将状态切换至 `PausedByHuman`；
2. 仅遍历 `PerSourceKeyTracker` 中归属于 `(source_host_id, agent_actor_id)` 的独立 256-bit HID 位图，下发 **Agent 专属 `KeyUpSweep`**（精准释放 Agent 可能按住的修饰键或鼠标键，**100% 不干扰人类当前正按住的物理按键**）；
3. 立即将当前物理人类事件透传放行并更新 `MdCoreSnapshotPod.active_agent_session`，同步通知发起端 AI Agent 本次注入已被人类接管；
4. 进入 `PausedByHuman` 冻结态后，内核直接拒绝该 Agent 后续所有注入请求，**必须等待人类在本地 UI 点击「恢复」或显式下发带人工确认的恢复意图**方可重新进入 `AgentActive`。

```mermaid
stateDiagram-v2
    [*] --> AgentIdle
    AgentIdle --> ObserveOnly : AuthLevel >= ObserveOnly 且请求只读观察
    AgentIdle --> AgentActive : AuthLevel == Interactive 且签发短租约
    ObserveOnly --> AgentActive : AuthLevel == Interactive 且升级交互租约
    ObserveOnly --> AgentIdle : 会话结束 / AuthLevel 降为 Off

    AgentActive --> PausedByHuman : 任意真实物理鼠标微动 / 按键 / 3xEsc (< 1ms 内核硬抢占 + Agent 专属 KeyUpSweep)
    AgentActive --> AwaitingConfirm : 触发高敏边界 (UAC / Winlogon / 锁屏 / 密码焦点)
    AgentActive --> AgentIdle : 租约 5s 心跳超时 / 正常结束 / 断连

    AwaitingConfirm --> AgentActive : 人类显式二次确认放行
    AwaitingConfirm --> PausedByHuman : 人类拒绝或触碰键鼠

    PausedByHuman --> AgentActive : 人类显式点击恢复授权
    PausedByHuman --> AgentIdle : 用户终止会话 / 租约过期
```

---

### 9.2 插槽二：能力位图预留、设备级零信任三级授权与高敏边界硬拦截 + 哈希链审计日志

#### 9.2.1 能力位图预留（`CapabilityFlags` Bits 32–35）

在 `midisplay-proto` 冻结的 64-bit `CapabilityFlags` 中已永久保留高位 4 个专属能力位（Phase 0–4 出厂全为 `0`）：
- **`CAP_SCREEN_CAPTURE`（Bit 32）**：声明本机支持向已授权的远端 AI Agent 按需提供单帧截屏或低帧率差异帧（供视觉理解模型看屏）。
- **`CAP_UI_TREE`（Bit 33）**：声明本机支持结构化无障碍控件树查询（macOS `AXUIElement` / Windows `UIAutomation` / Linux `AT-SPI2` / 鸿蒙 `ArkUI Inspector`），大幅减少视觉模型误点。
- **`CAP_AGENT_CONTROL`（Bit 34）**：声明本机本地策略允许接受来自已信任对端的 `ActorKind::AiAgent` 受控输入与文件交互（仅当本机 `AgentAuthLevel == Interactive` 时该位才置 `1`）。
- **`CAP_VIRTUAL_DISPLAY`（Bit 35）**：声明本机支持创建/绑定后台独立虚拟显示器（如 macOS `CGVirtualDisplay` / Windows `IddCx` 虚拟屏），使 AI Agent 在独立虚拟桌面上静默干活而完全不打扰人类主屏。

#### 9.2.2 设备级零信任三级授权闸门（`AgentAuthLevel`）

每台被控设备在本地配置文件中独立持久化 `AgentAuthLevel`（与 C ABI `MdAgentAuthLevel` 及 §3.2 命名完全统一），且受以下不可逾越的零信任约束：

| 授权档位 | 枚举值 | 生效行为与权限边界 |
|---|---:|---|
| **`Off`（出厂强制默认）** | `0` | **彻底物理拒绝**：对外宣告 Bits 32–35 全为 `0`，内核在网络入口直接丢弃所有 `ActorKind::AiAgent` 帧与截屏/控件树查询并返回 `MD_ERR_PERMISSION_DENIED` |
| **`ObserveOnly`（只读观察）** | `1` | 仅放行 `capture_screen` 与 `query_ui_tree` 只读观测，**硬性拦截一切键鼠注入、剪贴板写入与文件写入** |
| **`Interactive`（受控交互）** | `2` | 允许受人类 1 ms 抢占与高敏边界约束的键鼠、剪贴板与沙箱文件交互 |

> **零信任硬律**：任何远端节点或网络消息**永远无权单方面提升本机 `AgentAuthLevel` 档位**；档位切换只能由本机物理桌面用户在本地设置界面通过本机 UI 进程触发 `MdIntent` 修改。

#### 9.2.3 高敏安全边界自动挂起（Sensitive Boundary Auto-Suspend）

为杜绝 AI Agent 在无人值守时静默点击 UAC 提权「是」、修改系统安全设置或盲输银行/SSH 密码，`midisplay-runtime` 内置高敏边界拦截器：
- **触发信号源（直接复用现有薄壳信号）**：
  1. **Windows**：`MiDisplayInputService` 命名管道上报 `DesktopChanged` 进入 `DesktopKind::Winlogon` / `ScreenSaver` / `sessionLocked == true`，或 UIA 焦点控件 `IsPassword == true`；
  2. **macOS**：`IsSecureEventInputEnabled() == true`、屏幕锁定通知，或焦点控件角色为 `AXSecureTextField`；
  3. **Linux / 鸿蒙**：锁屏会话信号（`logind` `LockedHint` / 鸿蒙屏幕锁态）或密码输入法安全上下文。
- **硬拦截动作**：一旦上述任意信号触发，内核立即自动挂起一切 AI 键鼠注入，释放 Agent 按住的虚拟键，切换至 **`AwaitingConfirm`**（对应 `MD_AGENT_AWAITING_CONFIRM`）态并在主屏弹出人工二次确认提示；在获得本机人类显式授权前，任何 Agent 注入指令一律返回 `MD_ERR_PERMISSION_DENIED`。

#### 9.2.4 防篡改可检出本地 Keyed-BLAKE3 哈希链审计日志（`agent_audit.jsonl`）

每一次被放行或被拦截的 AI Agent 跨设备动作，都由 `midisplay-runtime` 顺序追加落盘至本机受保护的 `<data_dir>/audit/agent_audit.jsonl`。为防止本地恶意脚本回写伪造哈希链，采用由系统安全存储（macOS Keychain / Windows DPAPI `seal_secret`）保护的 32 字节审计密钥 `audit_mac_key` 计算 **Keyed-BLAKE3 MAC 链**（任何删行、改字或截断均可通过校验密钥秒级检出）：

```json
{
  "seq": 1042,
  "ts_utc_ms": 1797705676123,
  "agent_id": "claude-desktop-v1",
  "actor_id": 7,
  "source_host_id": "3f9a1c20-8b14-4d5e-9c11-7e20a1b84c01",
  "target_host_id": "a812d4e9-10c2-4f88-a3d0-5b91f44e9210",
  "action_kind": "inject_input.mouse_click",
  "target_bounds_or_digest": "display=DEL-12345@x=642,y=418;btn=left",
  "outcome": "allowed",
  "prev_hash_blake3": "<64-hex-prev-entry-keyed-blake3-digest>",
  "entry_hash_blake3": "<64-hex-keyed-blake3(audit_mac_key, canonical_json || prev_hash_blake3)>"
}
```

其中 `entry_hash_blake3 = blake3::keyed_hash(audit_mac_key, canonical_json_without_entry_hash || prev_hash_blake3)`；创世记录（`seq = 1`）的 `prev_hash_blake3` 为 64 个 `'0'`。

---

### 9.3 插槽三：Control Plane 透明视觉反馈快照（`active_agent_session`）与单色极简 Overlay 复用

透明可视化是建立人类对 AI Agent 信任的核心前提。第 7.1 节冻结的 `MdCoreSnapshotPod` 已内置固定大小的 **`MdActiveAgentSessionSummary active_agent_session`** POD 结构体（零堆指针、零动态分配，可直接穿透 Windows `WM_COPYDATA` `TrayProtocol::Snapshot`）：
- 包含 `state`（`Active | ObserveOnly | PausedByHuman | AwaitingConfirm`）、`auth_level`、`agent_name[32]`、`target_host_id[40]`、`target_display_key[64]`、`action_count` 与 `last_action_mono_us`；
- **零成本复用四端现有 `CursorPortalOverlay`**：当 `active_agent_session.state != MD_AGENT_IDLE` 时，四端现有的透明点击穿透 Overlay 仅需根据快照绘制一套完全遵循 `DESIGN.md` 的**单色极简视觉提示**（禁用 `#0071E3` / `#007AFF` 蓝与任何 Emoji）：
  - **屏幕四周 `2 pt` 克制单色细边框**（浅色桌面用低饱和深墨灰微透边框，深色桌面用柔白磨砂微光边框，`ObserveOnly` 为虚线细框、`Active` 为实线细框）；
  - **屏幕顶部居中微型 Liquid Glass 胶囊**：纯文字清晰显示 `Agent 正在操作（Claude Desktop）· 动一下鼠标立即接管`，右侧附「暂停」与「终止」两个高对比度单色微按钮，保障用户随时一眼掌握全局并一键夺回控制权。

---

### 9.4 插槽四：独立按需扩展入口 `midisplay-mcp` 架构预留（零主进程膨胀与 Defender 零误报）

为彻底隔离 AI Agent 协议生态（MCP / JSON-RPC）对 MiDisplay 主客户端体积、内存与杀软信誉的影响，Phase 5 的 AI 接入层严格设计为**主进程外的独立可选二进制 `midisplay-mcp`**（Workspace 预留 Crate `core-rs/crates/midisplay-mcp`）：

```mermaid
flowchart LR
    AI["AI Client (Claude Desktop / AGY / IDE)"] -->|"Stdio JSON-RPC 2.0 (MCP)"| MCP["midisplay-mcp (独立可选按需进程)"]
    MCP -->|"本地鉴权 IPC (Unix Socket 0600 / Named Pipe DACL)"| RT["MiDisplay Daemon (midisplay-runtime)"]
    RT -->|"MDF3 加密通道 + ActorKind::AiAgent"| PEER["Remote Host (AgentAuthLevel Gate + 审计日志)"]
    PEER -->|"1ms 人类抢占 / 高敏挂起"| OS["Target OS Thin Shell"]
```

- **预留 6 大标准 MCP 工具 Schema 契约**：

| MCP 工具名 | 最低目标授权档位 | 核心入参 Schema | 返回载荷与安全约束 |
|---|---|---|---|
| `list_hosts` | 需本机已开启 AI 桥接；对远端 `Off` 主机仅返回脱敏状态 `{ host_id, os, agent: "disabled" }` | `{}` | 仅对 `ObserveOnly / Interactive` 节点返回 `capability_flags`、`agent_auth_level` 与屏幕物理布局 |
| `capture_screen` | `ObserveOnly` | `{ host_id, display_key?, max_width?, format: "png"\|"webp" }` | 返回按需裁剪/缩放的屏幕帧与 `capture_ts_ms`；若目标处于锁屏/安全桌面返回隐私遮蔽错误 |
| `query_ui_tree` | `ObserveOnly` | `{ host_id, window_id?, max_depth?: 6 }` | 返回精简无障碍控件树（节点角色、标题、屏幕边界）；自动脱敏并隐藏所有密码框文本值 |
| `inject_input` | `Interactive` | `{ host_id, ops: [MoveAbs \| Click \| Scroll \| KeyHid \| TypeText], lease_id }` | 经 `ActorKind::AiAgent` 四维仲裁入队；受 `< 1 ms` 人类硬抢占与高敏边界挂起保护，全量记入 `agent_audit.jsonl` |
| `clipboard` | `ObserveOnly`(读) / `Interactive`(写) | `{ host_id, action: "read"\|"write", mime, text_or_base64? }` | 复用 M6 剪贴板 4 层防回环与密码管理器隐私过滤，严禁读取被 `ConcealedType` 标记的密文 |
| `transfer_file` | `Interactive` | `{ src_host_id, dst_host_id, src_paths[], dst_dir }` | 复用 M6 千兆多流引擎、BLAKE3 校验与 `SynergyPathSanitizer` 严格路径净化，仅允许写入授权工作目录 |

- **为何坚持「主进程外独立 `midisplay-mcp`」而非内嵌主进程**：
  1. **日常用户 `0 Byte` 额外负担**：99% 仅使用跨屏键鼠/音频/文件协同的普通用户根本不会启动 `midisplay-mcp`，`MiDisplay.exe` 驻留内存与安装包体积完全不受 MCP SDK 与 JSON-RPC 解析器膨胀影响；
  2. **零开放网络端口与 Defender 零误报**：`MiDisplay.exe` 绝不在本机监听 `127.0.0.1` HTTP/WebSocket 端口，仅在用户显式启用 AI 集成后开放仅限当前用户 DACL / `0600` 权限的本地 IPC 端点，从根源规避 Windows Defender 对“后台托盘 + 本地 HTTP 远程控制接口”的远控木马启发式误报。

---

### 9.5 远期 Phase 6 预留占位：应用窗口跨端拖拽投送（Window Teleport）

为支撑远期 **Phase 6「将本机任意应用窗口沿物理屏幕接缝直接拖入另一台电脑桌面继续交互（Window Teleport）」** 的产品演进，同时确保未来上线时**零新增防火墙端口、零握手不兼容**，现一次性在 `midisplay-proto` 与 `midisplay-net` 中锁定以下两处零开销协议占位：

1. **能力协商位预留（`CapabilityFlags` Bit 16 = `CAP_WINDOW_TELEPORT_RESERVED`）**：
   - 位于 `CapabilityFlags` 非 AI 能力扩展段首槽（`1u64 << 16`）；Phase 0–5 期间所有平台恒发 `0`，旧节点按 §3.2.1 未知位透传忽略规则天然向前兼容。
   - 未来启用时，仅当源主机（具备窗口级硬件采集能力：macOS `ScreenCaptureKit` `SCContentFilter(desktopIndependentWindow:)` / Windows `Windows.Graphics.Capture` `GraphicsCaptureItem` / Linux PipeWire Window Portal）与目标主机（具备透明宿主代理窗口合成与事件回传能力）同时宣告 `CAP_WINDOW_TELEPORT_RESERVED` 时，M3 拖拽跨缝状态机才激活动态窗口投送手势。
2. **单端口 `UDP 49530` 媒体流魔数预留（`"MDV1"` = `0x4D 0x44 0x56 0x31`）**：
   - 复用已被现网 `FirewallHelper.h` 放行的唯一实时媒体端口 **`UDP 49530`**，`net-io` 接收线程通过读取 UDP 数据报首 4 字节魔数执行 $O(1)$ 无锁分流：
     - `"MDA1"` / `"MDA2"` → `midisplay-audio`（实时音频流）；
     - `"MDK1"` → `midisplay-synergy`（有线 1000 Hz 相对鼠标微帧）；
     - **`"MDV1"`** → *（Phase 6 预留）* 硬件编码低延迟窗口纹理分片流（携带 `WindowSessionId`、`FrameSeq`、M2 `UnifiedCaptureTsUs` 及与 `MDA2` 同源的方向化 `media_key_{dir}` AEAD 认证标签；Phase 0–5 收到 `"MDV1"` 数据报直接静默丢弃并计数，零崩溃风险）。
   - 该预留使未来窗口跨端投送可直接共享 M2 统一时钟（实现音画唇音同步 `< ±5 ms`）与 M5 对等键鼠输入回传通道，全程无需改动任何防火墙或底层会话加密框架。
