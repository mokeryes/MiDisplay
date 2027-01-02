# 对等无主从双向共享键鼠架构与执行规格书（`SYMMETRIC_KVM_SPEC`）

- **文档状态**：已拍板立项规格书（Mission 6 `symmetric-kvm` 多波次并行编码唯一权威输入）
- **目标版本**：MiDisplay Dual-Platform Symmetric Soft KVM v2（macOS 13.0+ & Windows 10 2004+ / 11）
- **核心架构范式**：彻底去主从（Roleless Peer-to-Peer） · 全场唯一活跃共享光标 + 双端外设池化合体态 · 微秒级乒乓时钟同步（$\varepsilon$ 误差窗内 Mac 优先） · 双鼠 `MotionLease` 乐观 `0 ms` 起动与运动期 `100%` 物理鼠吞噬 · 双盘 `UnifiedKeyMergeQueue` 硬件时间戳微滑窗定序与双源修饰键并集
- **设计语言与工程基线**：根目录 [`DESIGN.md`](../DESIGN.md)（iOS 26 Liquid Glass 单色极简体系）与 [`AGENTS.md`](../AGENTS.md)

> [!IMPORTANT]
> **四大工程红线（Mission 6 全员 Worker 强制遵守）**
> 1. **$0 零付费稳定签名与零内核驱动底线**：严禁引入需付费 Apple Developer ID Kext / DriverKit 或 Windows EV 内核签名的虚拟 HID 驱动；macOS 维持 [`build.sh`](../build.sh) 分层稳定签名（锚定 `subject.OU` 的 Designated Requirement，不含 `cdhash`，确保「设备控制和数据访问」TCC 权限覆盖升级免重授）；Windows 复用现有 `LocalSystem + TokenUIAccess=1` 的 `MiDisplayInputService`（[`windows/service/InputHelperRuntime.cpp`](../windows/service/InputHelperRuntime.cpp)）穿透高权管理员窗口、UAC 安全桌面与 `Winlogon` 锁屏。
> 2. **无 Xcode 纯 `swiftc` 与 Windows 纯头文件 C++20 宿主机单测直编**：macOS 维持 `-target arm64-apple-macos13.0` 与 `x86_64-apple-macos13.0` 通用二进制直编，所有新增时钟校准、租约仲裁与按键定序算法必须落入 `macos/Sources/Core/` 以通过 [`test.sh`](../test.sh) 无硬件确定性回归；Windows 侧纯协议与状态机逻辑必须保持零 Win32 耦合（或 `#ifdef _WIN32` 隔离），支持在 macOS/Linux 宿主机直接通过 `clang++ -std=c++20 -Iwindows` 编译运行 `windows/tests/SoftKvmTests.cpp` 与 `windows/tests/InputServiceTests.cpp`。
> 3. **协议频段隔离与向后兼容**：TCP Control `49528` 上的操作码 `0x40–0x46` 及 UDP `49530` 已分配给跨设备音频混合器（见 [`docs/AUDIO_MIXER_SPEC.md`](AUDIO_MIXER_SPEC.md)）；本规格书所有新增/扩展线协议严格收敛在 **`0x01–0x02`（可选微秒时标 JSON 键）与 `0x30–0x36`（新增 `0x35 KvmClockSync` 25B 二进制乒乓帧、可选 `0x36 KvmEdgeGlow` 接缝预亮提示与 `0x32` 按 `kvmSymVer >= 2` 协商启用的时标尾部）**，确保与并行分支零协议号冲突且对旧版客户端 `100%` 向后兼容。
> 4. **Liquid Glass 单色视觉铁律**：严格遵循 [`DESIGN.md`](../DESIGN.md) 双层分离原则；全局禁用 `#0071E3` / `#007AFF` 蓝色与一切 Emoji，托盘 `↔` 闪烁箭头、N2 悬浮胶囊通知与设置页控件保持纯单色墨黑/钛灰与 `≤ 2%` `Jade`（`#1A9E6F`）在线信号点。

---

## 1. 架构总览与核心状态机定义

### 1.1 从「主从跨屏」到「对等无主从单共享光标 + 双端外设池化」的范式跃迁

现网 Soft KVM v1 架构强制将配对的两台电脑划分为 **`Controller`（主控端，macOS 默认）** 与 **`Controlled`（被控端，Windows 默认）**：
- 被控端在设置页被隐藏了「穿越快捷键」与「切源自动跟随焦点」，托盘右键菜单也彻底隐藏了跨屏开关胶囊；
- 在被控端按快捷键无法开启或关闭跨屏，在主控端开启跨屏（`ArmedLocal`）后两台电脑仍同时各自显示两颗独立光标，且只有主控端那一套物理键鼠可以推过接缝操控对端，被控端的物理键鼠无法反向跨入主控端；
- 跨设备文件拖拽（`0x2B`）、状态栏鼠标回报率广播、屏幕校准驱动端判定散落着大量硬编码 `role == .controller / .controlled` 门控（如 Windows [`SoftKvmEngine.cpp:7527`](../windows/SoftKvmEngine.cpp) 与 macOS [`SoftKvmController.swift:545`](../macos/Sources/App/SoftKvmController.swift)），一旦方向反转即出现死锁或报文误吞。

**Soft KVM v2（对等无主从架构）** 彻底废除 `Controller / Controlled` 设备角色概念，将双机键鼠协同重定义为**两个纯粹对称的全局工作态**：

1. **跨屏关闭态（Toggle OFF / `Locked` 独立态）**：
   - 两台电脑完全对等独立，各自屏幕保留各自的光标，各自的物理鼠标与物理键盘仅操控各自电脑；
   - 零空闲鼠标钩子损耗（Windows 非服务态不挂载 `WH_MOUSE_LL`，`MiDisplayInputService` 处于 `CaptureMode::Idle`；macOS 仅监听轻量热键而不拦截鼠标流）。
2. **跨屏开启态（Toggle ON / 全场单共享光标 + 双端外设池化合体态 `Pooled`）**：
   - 在**任意一端**按下本机 Toggle 快捷键（默认 Mac `⌃+⌘+K` / Windows `Ctrl+Alt+K`，或点击任意一端托盘右键「开启跨屏」胶囊），双端通过 LWW（Last-Writer-Wins）控制同步**同时直接进入合体态**：
     - **全场仅保留 1 颗可见活跃共享光标**，初始停留在**按下开启操作的那台电脑**（`activeFocusHostId = initiatorHostId`）的当前光标像素坐标；
     - **另一台电脑（`nonFocusHostId`）无需等待光标碰边，立即隐藏并安全停泊本地光标**，将其物理鼠标与物理键盘无缝汇入全局共享外设池；
     - **全对称双端外设操控**：无论这颗唯一共享光标当前位于 Mac 屏幕还是 Windows 屏幕上，**Mac 的物理键鼠与 Windows 的物理键鼠均可实时直接驱动这颗共享光标与当前焦点屏幕**；将共享光标推过双机共享拓扑接缝即平滑翻转 `activeFocusHostId`（`Mac ↔ Windows`），原焦点机立即隐藏停泊光标、新焦点机在接缝对应物理毫米映射点显形接棒！

```mermaid
flowchart TB
    subgraph Pool["双端共享外设池（Pooled Peripherals）"]
        M_Mac["Mac 物理鼠标 / 触控板"]
        M_Win["Windows 物理鼠标"]
        K_Mac["Mac 物理键盘"]
        K_Win["Windows 物理键盘"]
    end

    subgraph Sync["PeerClockSync 微秒统一时间轴（TCP 49528 · 0x35）"]
        CLK["16 组最低 RTT 滤波 Δθ + 动态误差窗 ε = clamp(minRtt/2, 250μs, 4000μs)<br/>|t_A - t_B| ≤ ε 异构严格判定 Mac 优先"]
    end

    subgraph Arb["Active Focus Host（当前持有唯一可见共享光标的宿主 F）"]
        ML["MotionLease 双鼠乐观仲裁器<br/>静止 0ms 即刻获锁 · <150ms 或按住鼠标键期间 100% 吞掉另一只物理鼠"]
        KQ["UnifiedKeyMergeQueue + PerSourceKeyTracker<br/>单盘 >500ms 0ms 直通 · 双盘同敲 Δ_hold (2~8ms) 时间戳定序 + 修饰键并集"]
        CUR["全场唯一可见共享光标 & 焦点窗口（0x4D494453 自注入防回环）"]
    end

    CLK -.-> ML & KQ
    M_Mac & M_Win -->|"本机直通 或 0x32 v2 带时标输入批"| ML
    K_Mac & K_Win -->|"本机原生键义 或 跨 OS 0xE2↔0xE3 映射"| KQ
    ML -->|"驱动唯一光标 / 越过共享接缝翻转 activeFocusHostId"| CUR
    KQ -->|"有序零粘滞按键流"| CUR
```

### 1.2 双端现网角色门控全量审计与清零映射表

经对双端源码逐行审计，以下所有基于 `KvmRole` / `SoftKvmRole` 的硬编码分支必须在 Mission 6 中彻底重构为基于**实时合体状态与活跃焦点宿主 `activeFocusHostId`** 的对称判定：

| 子系统模块 | macOS 现网角色门控位置 | Windows 现网角色门控位置 | 对等无主从重构目标 |
| :--- | :--- | :--- | :--- |
| **持久化与上下文角色枚举** | [`SoftKvmStateMachine.swift:89-214, 3112`](../macos/Sources/Core/Synergy/SoftKvmStateMachine.swift) `SoftKvmRole` / `SoftKvmRoleSyncResolver` / `SoftKvmContext.role`；[`Config.swift:497-500, 927-971`](../macos/Sources/Core/Config.swift) | [`SoftKvmProtocol.h:573-613, 801-880`](../windows/SoftKvmProtocol.h) `KvmRole` / `ResolveKvmRoleSync`；[`Config.cpp:740-776`](../windows/Config.cpp) `soft_kvm.json` | 废弃运行时角色分支与 `0x34 role_sync` 主动广播（收到旧端 `role_sync` 静默忽略保兼容）；`SoftKvmContext.init` 保留忽略型默认参数 `role: SoftKvmRole = .controller` 确保 [`ZeroTccCalibrationWorkspaceTests.swift:250,265`](../macos/Tests/ZeroTccCalibrationWorkspaceTests.swift) 零改动直编通过 |
| **Toggle 开关与 LWW 状态同步** | `SoftKvmStateMachine.swift:3531, 3678`（非 `.controller` 或 `.controlledByPeer` 拒绝 Toggle）；`L4447` `crossing_mode_sync` 单向镜像 | `SoftKvmProtocol.h:3368, 3442`（`NotController` 硬拒绝）；`L3912` `crossing_mode_sync` 单向更新 `m_remoteCrossingActive` | 升级 `0x34 crossing_mode_sync` 为对称 LWW（按 `(poolEpochMs, writerHostId)` 决胜）：任意一端触发 Toggle ON 即刻令发起端进入 `PooledLocalFocus`、对端直接隐藏光标进入 `PooledRemoteFocus`；任意一端触发 Toggle OFF 双端同步退回 `Locked` |
| **出站/入站接缝穿越与输入接收** | `SoftKvmStateMachine.swift:3810`（出站限 `.controller`）、`L4095`（入站 `0x30` 限 `.controlled`，否则发 `emergency_reclaim`）、`L4183`、`L4239`、`L4704-4759` | `SoftKvmProtocol.h:3514`（`Controlled` 禁出站）、`L3646`（返回后落 `Locked`）、`L3689`（`Controller` 拒收 `0x30`）、`L3785`、`L3846`（`Controller` 丢弃 `0x32`） | 移除全部 `role` 守卫：凡处于 `PooledLocalFocus` 均接受对端 `0x32` 并在光标越过接缝时发出 `0x30 KvmCrossEnter` 转入 `PooledRemoteFocus`；凡处于 `PooledRemoteFocus` 收到 `0x30`（或兼容 `0x31`）均显形光标转入 `PooledLocalFocus`；双端同毫秒对撞跨屏由 `CompareUnifiedEventOrder` 确定性裁决 |
| **底层钩子与 `InputService` 策略** | [`SoftKvmController.swift:1480-1487, 1695, 1777-1837`](../macos/Sources/App/SoftKvmController.swift)（`.controlled` 仅装 `EscapeOnly` Tap 且拦截器忽略 Toggle 快捷键） | [`SoftKvmEngine.cpp:954, 994-1012, 3964, 4068, 4860, 6293-6295`](../windows/SoftKvmEngine.cpp)（`Controlled` 清零 `toggleVk`、禁装 `WH_MOUSE_LL`、过滤非 Esc 键） | 双端完全对称：`Locked` 态均常驻监听本机 Toggle 快捷键（`0` 鼠标钩子开销）；进入合体态后双端均激活全量键鼠钩子（Windows `InputService` 始终下发有效 `toggleVk` 与动态物理鼠/双盘合并吞噬标志） |
| **双向文件拖拽（`0x2B`）** | `SoftKvmController.swift:545`（`0x2B(enter)` 晚到兜底硬编码 `effectiveRole == .controller`） | **`SoftKvmEngine.cpp:7527`**（`HandleDragSessionSync` 按 `config.role == KvmRole::Controller` 拦截全部 `0x2B(enter)`，导致反方向正向拖拽被误吞） | 彻底改为按**实时本机物理左键远端拖拽挂起态（`localPhysicalLeftHeldInRemote`）与当前焦点态**路由：本机物理鼠从远端拖回走 `ReverseInboundDrag`，对端物理鼠拖入本机走 `ClipboardAndFileSync` |
| **鼠标回报率广播与展示** | `SoftKvmController.swift:3347, 4191-4229`（仅 `.controller` 广播 `polling_rate_sync`，`.controlled` 被动展示） | `SoftKvmEngine.cpp:2416-2444, 2544`（仅 `Controller` 发送 `0x34 polling_rate_sync`） | 谁正在跨机发送非空 `0x32` 鼠标帧（`PooledRemoteFocus` 且持有 `MotionLease`），谁就是当前权威 `pollingHz` 广播源；本地直控或 `Locked` 态展示本机链路就绪档位 |
| **切源焦点跟随与实屏校准** | `SoftKvmStateMachine.swift:1916-1948, 3248, 4830`；[`ScreenCalibrationController.swift:209-252`](../macos/Sources/App/ScreenCalibrationController.swift) | `SoftKvmProtocol.h:3141, 3303, 4066, 4436, 4473`；[`AppState.cpp:8973, 9753, 9862`](../windows/AppState.cpp) | 双端均可触发 `switch_focus_handoff`；校准 `activeDriverHostId` 优先取当前活跃 `leaseOwner` / `activeFocusHostId`，独立 `Locked` 态取点击发起校准的那台主机 `localHostId` |
| **设置页、托盘菜单与 N2 HUD** | [`PeerSettingsView.swift:1183-1200`](../macos/Sources/App/PeerSettingsView.swift)；[`MenuBarController.swift:151, 814-837`](../macos/Sources/App/MenuBarController.swift)；`SoftKvmController.swift:4071-4160` | [`SettingsWindow.cpp:7567-7605, 7764-7798, 8488`](../windows/SettingsWindow.cpp)；[`ContextMenuWindow.cpp:966`](../windows/ContextMenuWindow.cpp)；[`TrayProtocol.h:535`](../windows/TrayProtocol.h) | 双端删除「设备角色（主控/被控）」配置行；常驻展示「穿越快捷键」「切源自动跟随焦点」及托盘跨屏/锁屏双胶囊；移除所有「主控端」字样 HUD 文案 |

### 1.3 核心对称状态机定义（`SymmetricKvmState` 与分布式状态向量）

每台主机维护统一的逻辑状态机（在 Swift `SoftKvmStateMachine` 与 C++20 `SoftKvm::SoftKvmStateMachine` 中保持 `1:1` 同构）：

#### 1.3.1 分布式共享合体账本（`PooledLedger`）
- `poolEpochMs: Int64`：由 `PeerLink.canonicalNowMs()` 生成的单调递增 LWW 纪元毫秒时标（每次 Toggle ON / Toggle OFF / Cursor Lock 切换或 `3×Esc` 时取 `max(canonicalNowMs, poolEpochMs + 1)`）。
- `poolWriterHostId: String`：写入当前 `poolEpochMs` 的主机 `PeerIdentityStore.hostId`（36 字符小写 UUID），用于同 `poolEpochMs` 确定性决胜。
- `poolMode: PoolMode`：
  - `.locked`（`0`）：跨屏关闭态（双端各自独立，双光标）。
  - `.pooledOpen`（`1`）：跨屏开启合体自由穿越态（全场 1 颗共享光标，双端键鼠池化，共享接缝开放）。
  - `.pooledCursorLocked`（`2`）：跨屏开启合体锁屏态（全场 1 颗共享光标锁定在当前 `activeFocusHostId` 屏幕内，禁止越过接缝，双端键鼠继续池化操控该屏幕）。
- `initiatorHostId: String`：本轮从 `.locked` 开启 `.pooledOpen` 的发起主机 UUID。
- `activeFocusHostId: String`：当前承载全场唯一可见共享光标与键盘输入焦点的宿主 UUID（`.locked` 时为空串 `""`）。
- `sessionId: UInt32`：每次进入合体态或发生 `activeFocusHostId` 跨屏焦点移交时单调递增的会话围栏 ID（用于隔离飞行中的陈旧 `0x32` 输入帧）。

#### 1.3.2 本机五态运行投影（兼容现有引擎状态枚举）

| 本机状态枚举（Swift / C++） | 对应旧态槽位 | 判定不变量 | 本机光标可见性与行为 | 本机物理鼠标职责 | 本机物理键盘职责 |
| :--- | :---: | :--- | :--- | :--- | :--- |
| **`disabled`** / `KvmState::Disabled (0)` | `0` | `!config.enabled && !calibrationActive` | 本机光标正常可见 | 100% 归本机 OS（零钩子） | 100% 归本机 OS（零钩子） |
| **`locked`** / `KvmState::Locked (1)` | `1` | `config.enabled && poolMode == .locked` | 本机光标正常可见（双机各 1 颗独立光标） | 100% 归本机 OS（零鼠标钩子开销） | 仅底层匹配本机 Toggle 快捷键，其余 100% 原生放行 |
| **`pooledLocalFocus`** / `KvmState::PooledLocalFocus (2)`<br>*（平滑兼容旧 `ArmedLocal`/`ControlledByPeer` 合一）* | `2` | `poolMode != .locked && activeFocusHostId == localHostId` | **全场唯一可见共享光标就在本机屏幕**；`poolMode == .pooledOpen` 时近边平滑淡入冰川青辉光 | 与对端鼠竞逐 `MotionLease`：本机持锁时 `0 ms` 原生驱动光标并检测接缝跨出；对端持锁时**底层钩子 `100%` 吞掉本机物理鼠**，放行对端 `0x4D494453` 注入帧移动光标与检测接缝返回 | 与对端键盘同入 `activeFocusHostId`：单盘 `0 ms` 直通；500 ms 双盘共现切入 `UnifiedKeyMergeQueue` 微滑窗定序 |
| **`pooledRemoteFocus`** / `KvmState::PooledRemoteFocus (3)`<br>*（平滑兼容旧 `CrossedToPeer`）* | `3` | `poolMode != .locked && activeFocusHostId == peerHostId` | **本机光标立即隐藏并安全停泊**（Mac `CGAssociate(0) + HideCursor`；Win `4×4` 隐形停泊盾窗 + `1×1 ClipCursor`） | 底层钩子 `100%` 拦截物理位移/点击/滚轮：当本机鼠赢得或乐观取得 `MotionLease` 时打包 `0x32 v2` 发往对端；对端鼠持锁时原地静默吞掉不发包 | 除本机 Toggle / 锁屏快捷键与 `3×Esc` 外，底层钩子 `100%` 吞掉本机按键并打微秒时标经 `0x32 v2` 发往对端 |
| **`calibrationFreeCross`**（正交叠加标志） | — | `calibrationSession.active == true` | 由校准会话接管接缝自由穿越，支持单按 `Esc` 提交退出校准而不破坏原合体态 | 允许驱动鼠无感跨屏对齐物理标尺 | `CalibrationEscInterceptor` 截停单按 `Esc`，`3×Esc` 紧急终止 |

```mermaid
stateDiagram-v2
    [*] --> Locked: 配对连接就绪 (config.enabled = true)

    Locked --> PooledLocalFocus: 本机按 Toggle 快捷键 / 点「开启跨屏」\n(activeFocus = Local, 广播 0x34 crossingActive=true)
    Locked --> PooledRemoteFocus: 收到对端 LWW 胜出 0x34 crossingActive=true\n(activeFocus = Peer, 立即隐藏并停泊本机光标!)

    PooledLocalFocus --> PooledRemoteFocus: 共享光标越过共享接缝 (无论由本机鼠或对端鼠推动!)\n发送 0x30 KvmCrossEnter + 本机 KeyUpSweep + 隐藏停泊本机光标
    PooledRemoteFocus --> PooledLocalFocus: 收到对端 0x30 KvmCrossEnter (或兼容 0x31)\n显形本机光标并定位至 (entryX, entryY)

    PooledLocalFocus --> PooledLocalFocus: 切换 Cursor Lock (托盘胶囊 / Shift+Toggle)\npoolMode: PooledOpen <-> PooledCursorLocked
    PooledRemoteFocus --> PooledRemoteFocus: 切换 Cursor Lock (托盘胶囊 / Shift+Toggle)\npoolMode: PooledOpen <-> PooledCursorLocked

    PooledLocalFocus --> Locked: 任一端按 Toggle OFF / 3×Esc / 断线 / 心跳超时\n双端全量 KeyUpSweep 归零
    PooledRemoteFocus --> Locked: 任一端按 Toggle OFF / 3×Esc / 断线 / 心跳超时\n恢复并显示本机停泊前光标 + 全量 KeyUpSweep
```

### 1.4 完整状态迁移与并发竞态裁决表

| 触发事件 | 当前状态 | 前置条件 / 竞态裁决规则 | 目标状态 | 关键副作用（Effects） |
| :--- | :--- | :--- | :--- | :--- |
| **本机按下 Toggle 快捷键**（或点托盘「开启跨屏」） | `Locked` | `ValidateTogglePreconditions()` 通过（本机已启用、Peer 在线、对端未拒、存在有效跨机重叠边） | `PooledLocalFocus` (`poolMode = .pooledOpen`) | `sessionId += 1`，`initiatorHostId = localHostId`，`activeFocusHostId = localHostId`；光标保留在当前坐标；发送 `0x34 crossing_mode_sync`；启动托盘 `700ms` `↔` 闪烁与 N2 开启通知 |
| **收到对端 `0x34 crossing_mode_sync(active=true)`** | `Locked` | 对端 `(epochMs, writerHostId)` LWW 新于本机账本，且本机 `config.enabled == true` | `PooledRemoteFocus` (`poolMode = .pooledOpen`) | 记录 `activeFocusHostId = msg.activeFocusHostId`（对端）；保存 `preParkCursorPos` 后**立即隐藏并停泊本机光标**；挂载全量键鼠钩子汇入外设池；同步启动托盘 `700ms` `↔` 闪烁与 N2 开启通知 |
| **双端同毫秒同时按 Toggle ON（LWW 并发冲突）** | 双端均刚从 `Locked` 乐观进入 `PooledLocalFocus` | 比较 `(msg.epochMs, msg.writerHostId)` vs `(localPoolEpochMs, localHostId)`：先比 `epochMs` 大者胜；相等时异构 **`macos` 优先**（同构小 `hostId` 优先） | 胜者保持 `PooledLocalFocus`；败者无感切入 `PooledRemoteFocus` | 败者收到胜者 `0x34` 后立即隐藏并停泊本机光标，将 `activeFocusHostId` 收敛至胜者，保证全场绝不残留 2 颗光标 |
| **共享光标推过接缝**（`poolMode == .pooledOpen`） | `PooledLocalFocus` | 越界命中 `ResolvedSeam`（无论当前 `MotionLease` 持有者是本机鼠还是对端鼠！文件拖拽中遵循 `14pt / 6pt` 滞回门限） | `PooledRemoteFocus` | 分配新 `sessionId`；对本机 `heldKeys[Local] ∪ heldKeys[Remote]` 执行本地 `KeyUpSweep`；隐藏并停泊本机光标；发送 `0x30 KvmCrossEnter`（携带当前 `leaseOwnerHostId` 与 `heldButtonsMask` 保证跨缝运动锁不断流！） |
| **双端极端延迟下同时发出 `0x30 KvmCrossEnter`（Glare 碰撞）** | `PooledRemoteFocus`（刚发出 `0x30` 尚未收到确认） | 使用第 2 章 `CompareUnifiedEventOrder` 比较双方 `0x30.unifiedTsUs`：先发生者（$\varepsilon$ 内 **Mac 优先**）的跨屏有效 | 先发方维持 `PooledRemoteFocus`；后发方撤回自身跨屏并落入 `PooledLocalFocus` | 后发方取消隐藏并把光标定位至先发方指定的 `(entryX, entryY)`，采纳先发方 `sessionId`，彻底杜绝双端同时隐藏光标的死锁（Zero Dual-Hidden-Cursor Invariant） |
| **本机或对端触发 Cursor Lock 切换**（托盘「锁定当前屏」或 `Shift + Toggle`） | `PooledLocalFocus` 或 `PooledRemoteFocus` | `poolMode` 在 `.pooledOpen` 与 `.pooledCursorLocked` 间翻转 | 保持原焦点宿主不变（`activeFocusHostId` 不变） | 锁定态关闭接缝穿越与边缘冰川青辉光，保留双端键鼠池化与单共享光标；广播 `0x34 crossing_mode_sync(crossingActive: true, cursorLockedOnPeer: locked)` 并弹 N2 锁屏/解锁通知 |
| **任一端按 Toggle OFF**（当处于 `PooledOpen` 或 `PooledCursorLocked`） | `PooledLocalFocus` 或 `PooledRemoteFocus` | 无条件允许任一端物理键盘或托盘菜单关闭跨屏 | 双端同步退回 `Locked` | 双端执行全量 `KeyUpSweep` + 鼠标按键释放 + 清空 `UnifiedKeyMergeQueue`；原 `PooledRemoteFocus` 端在 `preParkCursorPos`（或退出锚点）恢复并显形本地光标；原 `PooledLocalFocus` 端光标留在原地；停止 `700ms` 闪烁 |
| **任一端物理键盘连按 `3×Esc`（`800 ms` 内）** | 任意合体态或跨屏拖拽挂起态 | 忽略键盘自动连发（`isRepeat == false`）连续 3 次 `Esc` 按下 | 双端强制退回 `Locked` | 立即释放双端全部按键/鼠标键、中止挂起文件拖拽会话、发送 `0x33 KvmKeyUpSweep` + `0x34 emergency_reclaim` + `crossing_mode_sync(false)`，解除一切 `ClipCursor` / `CGAssociate(0)` |

### 1.5 核心系统边界不变量（Safety Invariants）

1. **单活跃光标守恒律（Single Visible Cursor Invariant）**：在稳态 `poolMode != .locked` 下，双机集合 $\{H_{\text{Mac}}, H_{\text{Win}}\}$ 中满足 `cursorVisible == true` 的主机数恒等于 **`1`**；在 `poolMode == .locked` 下恒等于 **`2`**。任何异常（TCP 断连、`1500 ms` 会话看门狗超时、系统睡眠/锁屏、进程崩溃退出）必须在 `≤ 50 ms` 内无条件恢复本机光标可见与自由移动。
2. **输入跳数有界律（Single-Hop Non-Looping Invariant）**：任意物理键鼠事件在跨机网络上的转发次数 `hops <= 1`。所有远端注入事件必须携带硬件级自注入标签 `0x4D494453`（`"MIDS"`），且底层钩子第 1 行无锁短路放行 `0x4D494453` 事件。
3. **按键配对守恒律（Zero Stuck Key / Button Invariant）**：每一个向 OS 注入的 `KeyDown(hid)` 或 `MouseButtonDown(btn)` 必被 `PerSourceKeyTracker` 或 `MotionLease` 记录；在焦点跨屏移交、Toggle OFF、`3×Esc`、租约抢占或网络闪断时，所有未配对按下的键与鼠标键必须 `100%` 合成配对 `Up` 事件释放。

---

## 2. `PeerClockSync` 微秒级乒乓时钟同步数学模型与 `Mac-First` 比较器规范

为实现双鼠标「谁先动归谁」与双键盘「同时打字按真实敲击微秒时刻定序」，双端必须在用户态建立独立于 NTP/系统日历时间跳变（免疫用户手动改系统时间或 Windows `w32time` 阶跃）的**微秒级单调时钟校准器 `PeerClockSync`**。

### 2.1 双端单调硬件微秒时钟源（Monotonic Microsecond Clock）

- **macOS（`macos/Sources/Core/Peer/PeerClockSync.swift`）**：
  - 采用 `mach_continuous_time()`（单调连续计数，系统短暂休眠唤醒期间亦不冻结倒退），配合进程启动时一次性缓存的 `mach_timebase_info_data_t`（Apple Silicon 为 `125 / 3` ns，Intel 为 `1 / 1` ns），使用 128 位整数乘法防止运行数月后 64 位乘法溢出：
    ```swift
    @inline(__always)
    static func monotonicNowUs() -> Int64 {
        let ticks = UInt64(mach_continuous_time())
        let (high, low) = ticks.multipliedFullWidth(by: UInt64(timebaseInfo.numer))
        let denomUs = UInt64(timebaseInfo.denom) * 1_000
        let (quotient, _) = denomUs.dividingFullWidth((high: high, low: low))
        return Int64(bitPattern: quotient)
    }
    ```
  - **`CGEvent.timestamp` 转换桥**：macOS 内核写入 `CGEvent.timestamp` 的时基为 `mach_absolute_time()` 纳秒值。每次钩子入口采样一次瞬时偏移 $\Delta_{\text{cont-abs}} = \text{contNowNs} - \text{absNowNs}$，将硬件事件时间戳无损换算至同一 `mach_continuous_time` 微秒轴：
    $$t_{\text{event,monoUs}} = \text{clamp}\!\left(\left\lfloor \frac{\text{Int64}(\texttt{event.timestamp}) + \Delta_{\text{cont-abs}}}{1000} \right\rfloor,\ t_{\text{now,monoUs}} - 50{,}000,\ t_{\text{now,monoUs}}\right)$$
- **Windows（`windows/PeerProtocol.h` & `windows/SoftKvmEngine.cpp`）**：
  - 采用 `QueryPerformanceCounter(&qpc)` 与缓存的 `QueryPerformanceFrequency(&qpf)`（现代 x64 / ARM64 Windows 恒为 `10 MHz`，分辨率 `0.1 μs`），通过商余拆分彻底规避 `qpc * 1'000'000` 64 位溢出：
    ```cpp
    inline int64_t MonotonicNowUs() noexcept {
        LARGE_INTEGER qpc{}, qpf{};
        QueryPerformanceCounter(&qpc);
        QueryPerformanceFrequency(&qpf); // 实际实现使用静态缓存频率
        int64_t const sec = qpc.QuadPart / qpf.QuadPart;
        int64_t const rem = qpc.QuadPart % qpf.QuadPart;
        return sec * 1'000'000LL + (rem * 1'000'000LL) / qpf.QuadPart;
    }
    ```
  - **底层钩子硬件时间戳提取**：在 `WH_KEYBOARD_LL` / `WH_MOUSE_LL`（及同机共享同一物理 QPC 计数器的 `MiDisplayInputService` `InputHelperRuntime` `HookThread`）回调入口第 1 行立即采样 `hookEntryQpcUs = MonotonicNowUs()`，并用内核事件入队毫秒时标 `KBDLLHOOKSTRUCT::time` / `MSLLHOOKSTRUCT::time` 扣除消息泵排队滞留 $\delta_{\text{q}} = \text{clamp}(\text{uint32\_t}(\text{GetTickCount}() - \text{llStruct.time}), 0\text{u}, 50\text{u})$：
    $$t_{\text{event,monoUs}} = \max\!\big(t_{\text{lastSourceMonoUs}},\ \texttt{hookEntryQpcUs} - 1000 \times \text{int64\_t}(\delta_{\text{q}})\big)$$

### 2.2 四时间戳乒乓协议（`0x35 KvmClockSync`）与 16 组最低 RTT 滤波器

#### 2.2.1 采样节奏与线程级零抖动回包
- **快速收敛突发期（Warmup Burst）**：当 `PeerLink` TCP Control（`49528`）完成握手且协商 `kvmSymVer >= 2` 时，以及每次从 `Locked` 切入 `PooledOpen` 时，立即连续发送 **`8` 组** 间隔 `25 ms` 的 `0x35 KvmClockSync(kind=0, Ping)`（`200 ms` 内填满半窗并锁定最低 RTT 基线）。
- **稳态巡航期**：合体激活态（`poolMode != .locked`）每 **`250 ms`** 发送 1 组 `0x35 Ping`（带宽开销仅 `(12 + 25) × 2 × 4 = 296 Bytes/s`！）；跨屏关闭态（`poolMode == .locked`）降频至每 **`2000 ms`** 1 组（或随 `0x01/0x02` 心跳捎带）。
- **Socket 接收线程原地回包**：接收端在网络读线程（macOS `PeerChannelSession.receiveQueue` / Windows `PeerLink::CtrlReadLoop` `THREAD_PRIORITY_ABOVE_NORMAL`）解出 `0x35(kind=0)` 后，**不切主线程/UI 线程**，立即采样 $t_2 = \texttt{MonotonicNowUs}()$，构造 `0x35(kind=1, t1, t2, t3=MonotonicNowUs())` 写入控制通道，使驻留时间 $(t_3 - t_2)$ 稳定控制在 `< 20 μs`。

#### 2.2.2 偏移量 $\Delta\theta$ 与动态不确定度 $\varepsilon$ 数学公式
设本机（Initiator $L$）发出 `Ping` 时刻为 $t_1$，对端（Responder $P$）收到时刻为 $t_2$、发出 `Pong` 时刻为 $t_3$，本机收到 `Pong` 时刻为 $t_4$：

1. **单次往返纯网络时延 $\text{rtt}_k$ 与相对时钟偏移 $\theta_k$（定义为 $T_P - T_L$）**：
   $$\text{rtt}_k = (t_4 - t_1) - (t_3 - t_2)$$
   $$\theta_k = \left\lfloor \frac{(t_2 - t_1) + (t_3 - t_4)}{2} \right\rfloor$$
   *有效性门控*：若 $\text{rtt}_k < 0$、$(t_3 - t_2) < 0$ 或 $\text{rtt}_k > 200{,}000\,\mu\text{s}$（TCP 重传或挂起尖峰），该样本直接丢弃（当窗口尚空时，允许 $\text{rtt}_k \le 500{,}000\,\mu\text{s}$ 作为临时初值）。

2. **最近 $W = 16$ 组滑动窗口最低 RTT 滤波（Minimum-RTT Clock Filter）**：
   维护容量为 `16` 的环形队列 $\mathcal{W} = \{(\text{rtt}_i, \theta_i)\}_{i=1}^{N}$（$1 \le N \le 16$）。因操作系统调度与 Wi-Fi CSMA/CA 排队延迟均为非负加性噪声，对称路径假设下的最小误差样本必对应窗口内最小 RTT 样本：
   $$i^* = \arg\min_{1 \le i \le N} \text{rtt}_i \quad (\text{若存在多个相同最小 }\text{rtt}\text{，取最新到达的样本})$$
   $$\text{minRttUs} = \text{rtt}_{i^*}, \qquad \Delta\theta_{L \to P} = \theta_{i^*}$$

3. **动态不确定度窗口 $\varepsilon$**：
   单向路径最大不对称误差理论上界为 $\text{minRttUs} / 2$。为吸收 USB/蓝牙外设轮询量化噪声（`125 Hz ~ 1000 Hz`）并防止恶劣 Wi-Fi 下不确定度窗口无界膨胀，定义：
   $$\varepsilon = \text{clamp}\!\left(\left\lfloor \frac{\text{minRttUs}}{2} \right\rfloor,\ 250\,\mu\text{s},\ 4000\,\mu\text{s}\right)$$
   - *有线千兆/雷电直连*（$\text{minRttUs} \approx 300 \sim 500\,\mu\text{s}$）：$\varepsilon = \mathbf{250\,\mu\text{s}}$（`0.25 ms`）；
   - *优质 5 GHz / 6 GHz Wi-Fi*（$\text{minRttUs} \approx 2400\,\mu\text{s}$）：$\varepsilon = \mathbf{1200\,\mu\text{s}}$（`1.2 ms`）；
   - *拥塞无线网封顶*：$\varepsilon \le \mathbf{4000\,\mu\text{s}}$（`4.0 ms`）；
   - *尚未完成首轮乒乓前的冷启动默认值*：$\varepsilon_{\text{bootstrap}} = 2000\,\mu\text{s}$，`isSynchronized = false`。

4. **全网唯一权威参考时间轴（Canonical Unified Microsecond Timeline）**：
   为确保双端无需二次协商即可将各自本地单调微秒时间戳 $t_{\text{local}}$ 映射到**同一个整数坐标轴 $T_{\text{unified}}$**：
   - **异构配对（`macos` $\leftrightarrow$ `windows`）**：**固定以 `macos` 端单调时钟为权威基准轴**！
     - Mac 端：$\Delta\theta_{\text{Mac}\to\text{unified}} \equiv 0 \implies \texttt{unifiedTsUs} = t_{\text{Mac,monoUs}}$；
     - Windows 端：$\Delta\theta_{\text{Win}\to\text{unified}} = \Delta\theta_{\text{Win}\to\text{Mac}} \implies \texttt{unifiedTsUs} = t_{\text{Win,monoUs}} + \Delta\theta_{\text{Win}\to\text{Mac}}$。
   - **同构配对（`macos` $\leftrightarrow$ `macos` 或 `windows` $\leftrightarrow$ `windows`）**：以归一化小写 **`hostId` 字典序较小的一端** 为权威基准轴（$\Delta\theta_{\text{minHost}\to\text{unified}} \equiv 0$），字典序较大的一端加上 $\Delta\theta_{\text{maxHost}\to\text{minHost}}$。

### 2.3 「$\varepsilon$ 内 Mac 优先」统一先后比较算子与严格全序等价定理

#### 2.3.1 成对比较公理（Pairwise Event Precedence Axiom）
给定已校准至统一时间轴的两个输入/租约事件 $A = (t_A, \text{os}_A, \text{hostId}_A, \text{seq}_A)$ 与 $B = (t_B, \text{os}_B, \text{hostId}_B, \text{seq}_B)$：

1. **同源因果保序（$\text{hostId}_A == \text{hostId}_B$）**：
   同一台物理主机的事件严格按本机单调递增序号判定：$\text{seq}_A < \text{seq}_B \implies A \prec B$（同源事件不套用跨机误差窗 $\varepsilon$，100% 保持单机击键先后因果律）。
2. **跨源比较（$\text{hostId}_A \neq \text{hostId}_B$）**：
   - 若 $|t_A - t_B| > \varepsilon$：严格按较小校准时间戳为先（$t_A < t_B \implies A \prec B$；$t_A > t_B \implies B \prec A$）；
   - 若 $|t_A - t_B| \le \varepsilon$（落在跨机时钟不确定度窗口内客观无法分辨先后，或数值完全相等 $t_A == t_B$）：
     - **异构配对（`macos` $\leftrightarrow$ `windows`）**：**严格判定 `macos` 优先**（若 $\text{os}_A == \texttt{"macos"}$ 且 $\text{os}_B == \texttt{"windows"}$，则 $A \prec B$）！
     - **同构配对（`macos` $\leftrightarrow$ `macos` 或 `windows` $\leftrightarrow$ `windows`）**：按归一化小写 `hostId` ASCII 字典序确定性兜底（$\text{hostId}_A.\text{lower}() < \text{hostId}_B.\text{lower}() \implies A \prec B$）。

#### 2.3.2 优先偏移三元组严格全序化约定理（Strict Total Order Reduction for `UnifiedKeyMergeQueue`）
在双键盘多事件并发排序队列中，直接对 `> 2` 个元素调用 `std::sort` / `Array.sort` 要求比较器必须满足**严格弱序传递性（Strict Weak Ordering）**。在双机配对集合 $\{P, S\}$ 中，令 $P$ 表示高优先级决胜端（异构配对下的 `macos` 端，或同构配对下较小 `hostId` 端），$S$ 表示次优先级端（异构配对下的 `windows` 端，或同构配对下较大 `hostId` 端）。

注意到对于任意 $p \in P$ 与 $s \in S$：
$$p \prec s \iff \big(|t_p - t_s| \le \varepsilon \ \lor\ t_p < t_s - \varepsilon\big) \iff t_p \le t_s + \varepsilon \iff (t_p - \varepsilon) \le t_s$$
$$s \prec p \iff t_s < t_p - \varepsilon \iff t_s < (t_p - \varepsilon)$$

且每个源内部在入队时均满足同源时间戳单调非减钳位（$\text{seq}_1 < \text{seq}_2 \implies t_1 \le t_2$）。因此，为每个事件 $e$ 定义**优先偏移排序三元组 $\mathcal{K}(e)$**：
$$\mathcal{K}(e) = \big(\tilde{t}(e),\ \text{prioRank}(e),\ \text{seq}(e)\big) \in \mathbb{Z}_{64} \times \{0, 1\} \times \mathbb{U}_{32}$$
其中：
- 若 $e$ 来自高优先端 $P$（**Mac 端**，或同构较小 `hostId`）：$\tilde{t}(e) = t(e) - \varepsilon$，$\text{prioRank}(e) = 0$；
- 若 $e$ 来自次优先端 $S$（**Windows 端**，或同构较大 `hostId`）：$\tilde{t}(e) = t(e)$，$\text{prioRank}(e) = 1$。

**定理**：按三元组字典序 $\mathcal{K}(A) <_{\text{lex}} \mathcal{K}(B)$ 排序：
1. 在任意两异源事件 $(p, s)$ 上与 2.3.1 成对比较公理 **`100%` 逻辑等价**（当 $\tilde{t}(p) == \tilde{t}(s)$ 即 $t_p - t_s == \varepsilon$ 边界点时，$\text{prioRank}(p) = 0 < 1 = \text{prioRank}(s)$ 严格保证 $p \prec s$）；
2. 在任意两同源事件 $(p_1, p_2)$ 或 $(s_1, s_2)$ 上严格保持 $\text{seq}_1 < \text{seq}_2 \implies e_1 \prec e_2$；
3. 作为 $\mathbb{Z}_{64} \times \{0,1\} \times \mathbb{U}_{32}$ 上的标准字典序，满足 `100%` 非自反性、反对称性与传递性，直接用于 C++ `std::sort` 与 Swift `Array.sort` **绝无未定义行为（Zero UB）**。

---

## 3. 双鼠标 `MotionLease` 乐观仲裁协议、双端底层钩子物理鼠屏蔽与零乒乓回环证明

### 3.1 `MotionLease` 乐观起动与运动互斥状态机

双鼠标仲裁器 `MotionLeaseArbiter` 以当前焦点宿主 `activeFocusHostId` 为权威裁决点，并在远端汇入宿主 `nonFocusHostId` 维护同步镜像以在源头抑制无效发包：

#### 3.1.1 核心定时与状态参数
- **`kMotionLeaseIdleTimeoutUs = 150_000`（`150 ms`）**：持锁鼠标最后一次有效物理动作后静默满 `150 ms` **且** 未按住任何鼠标按键（`holderButtonsMask == 0`）时，租约自动自然到期归还空闲池。
- **`kMotionLeaseRaceWindowUs = clamp(minRttUs + 4_000, 6_000, 60_000)`**：新租约乐观建立后的飞行 RTT 抢占仲裁窗口。
- **有效物理鼠标动作（Valid Physical Mouse Action）**：非零相对位移 `(dx != 0 || dy != 0)`、任意鼠标键按下 `MouseButtonDown`（左/右/中/侧键 X1/X2）、或非零滚轮 `(wheelX != 0 || wheelY != 0)`。*（注：`0x4D494453` 自注入事件与零位移光标停泊伪帧绝不视为物理动作。）*

```mermaid
sequenceDiagram
    participant WinM as Windows 物理鼠
    participant WinE as Win SoftKvmEngine (PooledRemoteFocus)
    participant MacC as Mac SoftKvmController (PooledLocalFocus · 唯一共享光标)
    participant MacM as Mac 物理鼠 / 触控板

    Note over WinE,MacC: 两鼠静止 >= 150ms (MotionLease = Idle)
    WinM->>WinE: 物理移动 dx=+8, dy=-3 (t_Win = 1000200 μs)
    WinE->>MacC: 0ms 乐观获锁! 发送 0x32 v2 (Flag=LeaseClaim, leaseStartTs=1000200)
    MacC->>MacC: 授予 leaseOwner = Win · CGAssociateMouseAndMouseCursorPosition(0)
    MacC->>MacC: 注入 0x4D494453 移动 Mac 共享光标 (+8, -3)
    MacM->>MacC: 用户同时碰了 Mac 鼠标 (t_Mac = 1045000 μs, 晚 44.8ms > ε)
    MacC--xMacM: handleTapEvent 见 leaseOwner==Win (<150ms): return nil 100% 吞掉!
    Note over WinM,MacC: Win 鼠停手 >= 150ms 且无按键按住 -> MotionLease 自动到期
    MacM->>MacC: Mac 鼠移动 (+4, +2) -> 0ms 获锁! CGWarp(injectedPos) + CGAssociate(1) 无跳变接棒!
```

#### 3.1.2 仲裁转移规则（四条铁律）
1. **静止态 `0 ms` 零缓冲乐观起动**：
   - 当 `holderHostId.isEmpty` 或 `(nowMonoUs - lastHolderActivityMonoUs >= 150_000 && holderButtonsMask == 0)` 时，任意一只物理鼠标产生有效动作，**立即以 `0 ms` 延迟**成为 `holderHostId`，记录 `leaseStartUnifiedTsUs = eventUnifiedTsUs`、`lastHolderActivityMonoUs = nowMonoUs` 与 `holderButtonsMask`。
   - 若起动鼠位于 `activeFocusHostId`，立即广播一条轻量 `0x34 KvmControlSync(action: "motion_lease_sync", leaseOwnerHostId: localHostId, leaseStartUnifiedTsUs: t0)` 通知对端抑制源头发包；若起动鼠位于 `nonFocusHostId`，直接在首包 `0x32` 置位 `kBatchFlagMotionLeaseClaim (0x0010)` 携带 `leaseStartUnifiedTsUs` 发往焦点端，零额外握手往返！
2. **飞行 RTT 窗口内同起动微秒抢占（Sub-RTT Glare Preemption）**：
   - 若宿主 $A$ 刚在 $t_A$ 乐观获取租约，在 `kMotionLeaseRaceWindowUs` 窗口内收到对端 $B$ 发来的新租约声明 $t_B$（$B$ 在收到 $A$ 的通知前也已从静止起动）：
   - 调用第 2.3 节 `CompareUnifiedEventOrder(B(t_B), A(t_A), epsilonUs)`：
     - **若 $B \prec A$**（$t_B < t_A - \varepsilon$，或 $|t_B - t_A| \le \varepsilon$ 且 **$B$ 是 Mac**）：**立即无感抢占移交 `MotionLease` 给先动方 $B$**！若 $A$ 在这几毫秒内曾乐观按下过鼠标键，立即为 $A$ 合成配对 `MouseButtonUp` 清理后切换 `holderHostId = B`，并执行 $B$ 的输入帧；
     - **若 $A \prec B$**：$A$ 保持租约，$B$ 的竞败帧被静默丢弃，并回发一次 `motion_lease_sync(holder = A)` 令 $B$ 停止后续发包。
3. **运动与拖拽期间 `100%` 绝对互斥**：
   - 只要 `nowMonoUs - lastHolderActivityMonoUs < 150_000` **或** `holderButtonsMask != 0`（持锁鼠正在按住左/右键拖拽或长按，哪怕手停顿数秒不动！），另一只非持锁物理鼠标产生的一切 `Move / ButtonDown / ButtonUp / Wheel` **必须在底层钩子 `100%` 吞掉忽略**。
4. **跨屏越界租约连续继承**：
   - 当持锁鼠标 $H$ 将共享光标推过接缝使 `activeFocusHostId` 从 $F_1$ 切换到 $F_2$ 时，`0x30 KvmCrossEnter` 显式携带 `leaseOwnerHostId = H` 与 `heldButtonsMask`，$F_2$ 接棒后 $H$ 继续无缝持有 `MotionLease`，中途绝不发生二次失锁或被另一只静止鼠误抢。

### 3.2 macOS 底层钩子物理鼠屏蔽与无跳变交接规范（`activeFocusHostId == Mac`）

当唯一共享光标位于 Mac 屏幕上（Mac 处于 `PooledLocalFocus`）时，根据 `MotionLease` 归属分两种硬件耦合态切换：

1. **当 `leaseOwner == Win`（远端 Windows 鼠标持锁驱动 Mac 光标）**：
   - **解耦但不隐藏光标**：在 `leaseOwner` 切为 `Win` 的瞬间，读取当前精确光标坐标 `injectedCursorPos = CGEvent(source: nil)?.location ?? lastKnownCursorPos`，调用 **`CGAssociateMouseAndMouseCursorPosition(0)`**（置 `isMouseDissociated = true`），**绝不调用 `CGDisplayHideCursor`**（光标在 Mac 屏上保持 `100%` 清晰可见！）。
   - **远端 `0x32` 帧注入与放行**：收到 Windows 发来的 `0x32` 相对位移 `(dx, dy)` 时，在虚拟桌面有效屏域（含相邻多显示器拼接过渡区）内更新 `injectedCursorPos`，生成对应 `.mouseMoved` / `.leftMouseDragged` / `.rightMouseDragged` / `.otherMouseDragged` `CGEvent`，打上 **`event.setIntegerValueField(.eventSourceUserData, value: 0x4D494453)` (`"MIDS"`)**，调用 `event.post(tap: .cghidEventTap)` 注入（配合已有的 `MacBackgroundCursorBridge` `"SetsCursorInBackground" = kCFBooleanTrue` 实时移动硬件光标图像并驱动悬停高亮）。
   - **`.cghidEventTap` `100%` 吞掉 Mac 物理鼠标与内建触控板**：
     - `handleTapEvent` 首行检测到 `event.getIntegerValueField(.eventSourceUserData) == 0x4D494453` → **立即无锁放行 `Unmanaged.passUnretained(event)`**；
     - 任何 `eventSourceUserData != 0x4D494453` 的本地硬件鼠标/触控板事件（`.mouseMoved`、`.left/right/otherMouseDown/Up/Dragged`、`.scrollWheel`）到达 `handleTapEvent` 时：因 `CGAssociateMouseAndMouseCursorPosition(0)` 已阻断内核直接改写光标坐标，且回调判定 `state == .pooledLocalFocus && motionLease.isHeldByPeer(at: nowUs)` 后直接 **`return nil`**，Mac 物理鼠与触控板的一切位移、点击、双指滚动被 **`100%` 彻底吞噬**，Mac 屏幕上的共享光标丝毫不受干扰！
   - **推过接缝跨回 Windows**：在 `injectedCursorPos` 每次累加 `Win` 发来的 `(dx, dy)` 后，直接将其送入 `stateMachine.handleLocalCursorMove` 检测共享接缝；一旦越过返回 Windows 的接缝，Mac 立即隐藏光标（`CGDisplayHideCursor`）转入 `PooledRemoteFocus` 并向 Windows 发送 `0x30 KvmCrossEnter(leaseOwnerHostId: Win)`，Windows 显形光标由 Windows 物理鼠 `0 ms` 原生继续接管！
2. **当 `Win` 鼠停手 `≥ 150 ms` 且无按键按住，Mac 物理鼠标重新移动接棒（Zero-Jump Re-association）**：
   - 在首帧获锁的 Mac 物理鼠标事件中，若 `isMouseDissociated == true`：
     1. 先执行 **`CGWarpMouseCursorPosition(injectedCursorPos)`** 将 WindowServer 内核隐藏物理锚点精确对齐至 `Win` 鼠最后停驻的 `injectedCursorPos`；
     2. 立即武装 `postWarpDeltaFilter.arm(atNs: nowNs)` 过滤 WindowServer 因 `CGWarp` 可能派发的 1~2 帧历史锚点差值伪增量；
     3. 调用 **`CGAssociateMouseAndMouseCursorPosition(1)`**（置 `isMouseDissociated = false`）恢复内核硬件直连，随后原样放行后续 Mac 物理鼠标帧——**实现 `injectedCursorPos` 像素级原地零跳变交接**！

### 3.3 Windows 底层钩子、`MiDisplayInputService` 物理鼠屏蔽与 `SetCursorPos` 清理规范

#### 3.3.1 跨屏远端焦点态（`activeFocusHostId == Mac`）崩溃安全光标隐藏盾窗（`CursorParkingShieldHwnd`）
现网 Windows 在 `CrossedToPeer` 时仅调用 `1×1 ClipCursor` 而未隐藏光标图像（导致 Windows 屏边残留一颗静止白箭头，违反「全场仅 1 颗可见共享光标」铁律）。同时，Win32 全局 `SetSystemCursor` 一旦遭遇进程崩溃会永久破坏整个系统的光标注册表直至注销。为此，Windows 采用 **`100%` 崩溃免疫的 `CursorParkingShieldHwnd` 方案**：
- 在 `workerThread` 创建 1 个 `4×4` 像素无边框顶层工具窗口 `CursorParkingShieldHwnd`：
  - 样式：`WS_POPUP`，扩展样式：`WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED`（**注意：严禁加 `WS_EX_TRANSPARENT`**，确保 Win32 光标命中测试 `WM_NCHITTEST` 落在该窗口 `HTCLIENT` 上！）；
  - 透明度：`SetLayeredWindowAttributes(shieldHwnd, 0, 1, LWA_ALPHA)`（Alpha = `1/255 ≈ 0.39%`，人眼 `100%` 完全透明不可见，但 DWM 与 `win32k` 视其为有效命中表面）；
  - 窗口类 `hCursor = nullptr`，且在 `WndProc` 中处理：
    - `WM_SETCURSOR`：`::SetCursor(nullptr); return TRUE;`
    - `WM_MOUSEACTIVATE`：`return MA_NOACTIVATEANDEAT;`
- 当进入 `PooledRemoteFocus` 时：
  1. 记录停泊前光标位置 `preParkCursorPt`；
  2. 计算当前显示器工作区右上安全停泊点 `parkPt = (max(rcWork.left + 1, rcWork.right - 2), min(rcWork.bottom - 2, rcWork.top + 1))`（避开任务栏悬停预览与窗口热区）；
  3. 调用 `SetWindowPos(shieldHwnd, HWND_TOPMOST, parkPt.x - 2, parkPt.y - 2, 4, 4, SWP_NOACTIVATE | SWP_SHOWWINDOW)`，将光标 `SendInput` 绝对定位至 `parkPt` 并施加 `1×1` `ClipCursor({parkPt.x, parkPt.y, parkPt.x + 1, parkPt.y + 1})`（同时在 `WH_MOUSE_LL` / `InputService` 吞掉全部点击与移动，故 `shieldHwnd` 绝不会抢夺当前活跃窗口焦点！）；
  4. **崩溃自愈性**：若进程被 `TerminateProcess` 强杀，Windows 内核自动销毁 `shieldHwnd` 并释放 `ClipCursor`，系统光标瞬间恢复原状，**零系统光标污染**！

#### 3.3.2 焦点在 Windows 且 Mac 鼠持锁运动（`activeFocusHostId == Win && leaseOwner == Mac`）
1. **彻底根除 `SetCursorPos` `dwExtraInfo == 0` 残余注入回退**：
   - 审计发现现网 [`SoftKvmEngine.cpp:346, 2745, 2930`](../windows/SoftKvmEngine.cpp) 在 `ControlledByPeer` 跨入或绝对定位失败回退中调用了 `::SetCursorPos(x, y)`。由于 `::SetCursorPos` 产生的 `WH_MOUSE_LL` 事件带有 `LLMHF_INJECTED` 但 **`dwExtraInfo == 0`（无法附带 `0x4D494453ULL`）**，会与物理/第三方驱动注入判定混淆。
   - **强制规范**：删除上述三处注入路径中的 `::SetCursorPos` 回退！所有跨入落点（Entry Warp）与远端鼠标移动统一通过 `SendInput`（跨入使用 `MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK` + 虚拟桌面 `[0, 65535]` 归一化坐标 + **`mi.dwExtraInfo = 0x4D494453ULL`**；相对移动使用 `MOUSEEVENTF_MOVE` + `(dx, dy)` + **`mi.dwExtraInfo = 0x4D494453ULL`**；高权/UAC/锁屏桌面统一经 `InputServiceClient::SubmitInjectBatch` 由 `InputHelperRuntime::InjectThread` 注入带 `0x4D494453ULL` 的 `SendInput`）。
   - 同时**正式退役**旧版 `1200 ms` 被控闲置抢占逻辑（`SoftKvmEngine.cpp:4745-4778` `OnLocalPhysicalActivityWhileControlled` 与 `SoftKvmStateMachine.swift:3782`），统一由 `150 ms` `MotionLease` 仲裁器取代！
2. **进程内 `WH_MOUSE_LL` 与高权 `MiDisplayInputService` 对称过滤真值表（100% 兼容罗技 G HUB / 雷蛇 Synapse）**：
   - 在 [`windows/service/InputHelperRuntime.cpp:2328-2413`](../windows/service/InputHelperRuntime.cpp) `HandleMouseHook` 中，将 `(ms->flags & LLMHF_INJECTED) != 0` 填入 `RawMouseInput::isInjected`；并在 `UpdateCapturePolicy` 新增位标志 **`kPolicySwallowLocalMouseForPeerLease = 0x02`**（当且仅当 `state == PooledLocalFocus && motionLease.holder == peerHostId` 时置 `1`）。
   - 无论是进程内 `MouseHookProc` 还是高权/UAC/PIN 桌面上的 `InputHelperRuntime` + `ControllerHookPolicyEngine::OnMouse`，严格执行以下 **4 行确定性真值表**：

| 钩子判定顺序 | 条件谓词 | 钩子返回值 | 业务与驱动兼容语义 |
| :---: | :--- | :--- | :--- |
| **1** | `ms.dwExtraInfo == 0x4D494453ULL` (`"MIDS"`) | `CallNextHookEx`（零锁放行） | 本软件注入的远端鼠标移动/点击/滚轮，直接驱动 Windows 共享光标，**绝不进入状态机或回传对端** |
| **2** | `state == PooledLocalFocus && leaseOwner == Peer`（即 `kPolicySwallowLocalMouseForPeerLease == 1`） | **`return 1`（100% 吞掉）** | Mac 鼠正持锁操控 Windows 共享光标：Windows 物理鼠标硬件帧（`LLMHF_INJECTED == 0`）及 Windows 本机罗技 G HUB / 雷蛇宏侧键合成帧（`LLMHF_INJECTED != 0`）**全部在内核钩子层彻底拦截吞噬**，系统光标零抖动 |
| **3** | `state == PooledLocalFocus && leaseOwner != Peer`（空闲或 `Win` 鼠持锁） | `CallNextHookEx`（放行并续期 `Win` 租约） | Windows 物理鼠（`0 ms` 原生移动）**以及** 罗技 G HUB / 雷蛇 Synapse 侧键宏（`LLMHF_INJECTED != 0 && dwExtraInfo != 0x4D494453ULL`）正常获锁生效并参与接缝越界检测 |
| **4** | `state == PooledRemoteFocus`（光标在 Mac 屏，Win 光标已隐形停泊） | **`return 1`（100% 吞掉）** | 若 `leaseOwner == Mac` 则静默丢弃不发包；若租约空闲或 `leaseOwner == Win` 则提取 `(ms.pt - parkPt)` 位移及按键/滚轮（含 G HUB / 雷蛇侧键宏）打包 `0x32 v2` 发往 Mac |

### 3.4 零乒乓回环形式化证明（Zero Ping-Pong Loop Theorem）

**定理**：在双机对称合体架构下，任意一次物理鼠标或物理键盘动作 $e_0$ 触发的跨机网络报文数 $N_{\text{net}}(e_0) \le 1$，系统不存在任何有限或无限输入回环。

**证明**：
1. **本机焦点路径**：若产生 $e_0$ 的物理外设连接在当前焦点机 $F = \texttt{activeFocusHostId}$ 上：
   - 鼠标事件或单盘直通键盘事件直接由 OS 消费（$N_{\text{net}} = 0$）；
   - 双盘共现期被本机钩子拦截入 `UnifiedKeyMergeQueue` 的本机键盘事件，定序出队后仅在 $F$ 本机注入带 `0x4D494453` 签名的合成事件 $e_1$，不写入 `outboundQueue`（$N_{\text{net}} = 0$，最多发送 1 次幂等控制面 `motion_lease_sync` 且对端处理 `0x34` 不产生输入注入）。
2. **远端汇入路径**：若产生 $e_0$ 的物理外设连接在非焦点机 $\bar{F}$ 上：
   - $\bar{F}$ 钩子拦截吞掉 $e_0$，向 $F$ 发送 **1** 个 `0x32` 帧（$N_{\text{net}} = 1$）；
   - $F$ 收到 `0x32` 后（已彻底清除无标 `SetCursorPos` 注入分支），通过 `CGEvent.post(.cghidEventTap)`（置 `eventSourceUserData = 0x4D494453`）或 `SendInput`（置 `dwExtraInfo = 0x4D494453ULL`）注入合成事件 $e_1$；
   - $F$ 的底层钩子（含 `CGEventTap`、`WH_MOUSE_LL/WH_KEYBOARD_LL` 与 `InputHelperRuntime`）均在第 1 分支匹配 `tag(e_1) == 0x4D494453` 短路放行至窗口子系统，$e_1$ **零概率进入** $F$ 的状态机、租约仲裁器或网络发送队列。
   因此 $\forall e_0,\ N_{\text{net}}(e_0) \in \{0, 1\}$，乒乓回环在拓扑与代码路径上严格不可达。 $\blacksquare$

---

## 4. 双键盘 `UnifiedKeyMergeQueue` 微滑窗时间戳定序、双源修饰键并集与 `InputService` 协同规范

### 4.1 双源按键路由与跨 OS 修饰键对称映射不变量

在合体态（`PooledOpen` 或 `PooledCursorLocked`）下，双端物理键盘（除了在各自本机钩子顶层优先匹配的**本机 Toggle 快捷键**、**`Shift + Toggle` 锁屏快捷键**与 **`3×Esc` 紧急释放**外）全部路由至当前 `activeFocusHostId`：

- **本机物理键盘（`KeySource::Local`）**：与当前焦点窗口同属一个 OS，**100% 保持本机原生键位语义**（不调用跨 OS 修饰键交换）。
- **远端物理键盘（`KeySource::Remote`）**：发送端在 `0x32` 中始终传输物理键原始 USB HID Usage ID（Page `0x07`，`0x0004..0x00E7`）；接收端（`activeFocusHostId`）在入队/注入前调用现网已验证的对合映射函数 `HidKeyMap.applyPeerModifierMap(hidUsage, localOs: localOs, peerOs: peerOs)`（[`HidKeyMap.swift:327`](../macos/Sources/Core/Synergy/HidKeyMap.swift) / [`windows/HidKeyMap.h:272`](../windows/HidKeyMap.h)）：
  - 当异构配对（`Mac ↔ Windows`）且 `swapCmdCtrl == true` 时：对称互换 `LeftAlt (0xE2, Mac ⌥) ↔ LeftGui (0xE3, Mac ⌘ / Win 键)` 与 `RightAlt (0xE6) ↔ RightGui (0xE7)`，`Control (0xE0/0xE4)` 与 `Shift (0xE1/0xE5)` 保持不变；
  - 当同构配对（`Mac ↔ Mac` 或 `Windows ↔ Windows`）时：原样直通零互换。

### 4.2 单盘 `0 ms` 直通与双盘同敲微滑窗定序队列（`UnifiedKeyMergeQueue`）

焦点机 `activeFocusHostId` 维护双盘活跃度检测器与微滑窗定序队列 `UnifiedKeyMergeQueue`：

#### 4.2.1 共现检测窗口与 `0 ms` 快径（Single-Keyboard Fast-Path）
记录本机物理键盘与远端物理键盘各自最近一次非快捷键击键到达的本机单调微秒时标 `lastKeyArrivalMonoUs[Local]` 与 `lastKeyArrivalMonoUs[Remote]`，定义共现阈值 **`kDualKeyCoActiveWindowUs = 500_000`（`500 ms`）**：

- **单盘快径 A（仅本机键盘活跃：`nowMonoUs - lastKeyArrivalMonoUs[Remote] > 500_000` 且 `queue.isEmpty`）**：
  - 本机钩子同步更新 `perSourceKeys.onKey(source: .local, hid, isDown)`：
    - 若 `perSourceKeys.heldModifiers(for: .remote)` 为空：钩子**直接放行原始硬件事件**（macOS `passUnretained` / Windows `CallNextHookEx`），并标记该键在 `nativePassthroughDownSet` 中以便其配对 `KeyUp` 零粘滞释放——**端到端附加延迟 `0.00 ms`**！
    - 若远端键盘此时恰好长按着某颗修饰键（如远端按住 `Shift`，本机敲 `'a'`）：macOS 在原事件上叠加合成修饰键并集标志（`applyingSynthesizedFlags`）后 `0 ms` 原地返回；Windows 因远端 `Shift` 已通过 `SendInput` 处于内核按下态，本机 `'a'` 原生放行即自动被内核合成为大写 `'A'`！
- **单盘快径 B（仅远端键盘活跃：`nowMonoUs - lastKeyArrivalMonoUs[Local] > 500_000` 且 `queue.isEmpty`）**：
  - 收到 `0x32` 远端按键帧后**不进等待窗**，立即更新 `perSourceKeys.onKey(source: .remote, mappedHid, isDown)` 并带 `0x4D494453` 标签直通注入——**排队附加延迟 `0.00 ms`**！

#### 4.2.2 双盘 `500 ms` 共现微滑窗定序态（Co-Active Micro-Window Ordering）
当两把物理键盘在 `500 ms` 窗口内均发生击键（`nowMonoUs - lastKeyArrivalMonoUs[Local] <= 500_000 && nowMonoUs - lastKeyArrivalMonoUs[Remote] <= 500_000`）时，自动进入微滑窗定序态：

1. **双源统一拦截入队**：
   - 本机钩子对新按下的物理按键返回吞噬（macOS `return nil` / Windows `return 1`），提取硬件校准时间戳 `unifiedTsUs` 与单调 `localKeySeq` 推入 `UnifiedKeyMergeQueue`；
   - *(过渡期配对保护：若某颗本机物理键在切入共现态之前是以原生直通方式按下的，即位于 `nativePassthroughDownSet` 中，其物理 `KeyUp` 到达时清除该集合并同样入队按序以 `0x4D494453` 注入 `KeyUp`，确保内核按键状态表干净复位。)*
   - 远端 `0x32 v2` 按键按尾部携带的逐事件精确 `unifiedTsUs = baseUnifiedTsUs + relOffsetUs[i]` 与 `sourceSeq = firstSourceSeq + i`（修饰键已完成 `applyPeerModifierMap` 转换）推入同一 `UnifiedKeyMergeQueue`。
2. **动态微型定序保持窗口 $\Delta_{\text{hold}}$**：
   $$\Delta_{\text{hold}} = \text{clamp}\!\left(\left\lfloor \frac{\text{minRttUs}}{2} \right\rfloor + 1500\,\mu\text{s},\ 2000\,\mu\text{s},\ 8000\,\mu\text{s}\right)$$
   - 有线直连（$\text{minRttUs} = 400\,\mu\text{s}$）：$\Delta_{\text{hold}} = \mathbf{2000\,\mu\text{s}}$（`2.0 ms`）；
   - 5 GHz Wi-Fi（$\text{minRttUs} = 3000\,\mu\text{s}$）：$\Delta_{\text{hold}} = \mathbf{3000\,\mu\text{s}}$（`3.0 ms`）；
   - 高抖动无线环境严格封顶 **`8000 μs`（`8.0 ms`）**，远低于人类打字感知阈值（`~25 ms`）。
3. **全序重排与双条件即时出队**：
   - 队列按第 2.3.2 节严格全序键 **$\mathcal{K}(e) = (\tilde{t}(e), \text{prioRank}(e), \text{seq}(e))$** 维护最小堆/有序数组（当 $|t_{\text{Mac}} - t_{\text{Win}}| \le \varepsilon$ 时 **Mac 击键严格排在 Windows 击键之前**；当 $|t_{\text{Mac}} - t_{\text{Win}}| > \varepsilon$ 时严格按真实发生时刻排序；同盘击键严格保 `sourceSeq` 顺序）。
   - 队首事件 $e_{\text{head}}$ 满足以下任一条件立即出队并通过 `PerSourceKeyTracker` 带 `0x4D494453` 注入：
     1. **驻留到期**：`nowMonoUs - e_head.enqueueMonoUs >= Δ_hold`（由 `1 ms` 粒度高精度定时器驱动）；
     2. **对立源因果水位超越（Early Watermark Flush）**：已收到对立源更新的事件 $e_{\text{other}}$ 满足 $\mathcal{K}(e_{\text{head}}) <_{\text{lex}} \mathcal{K}(e_{\text{other}})$（因对立源后续事件时间戳单调非减，绝不可能再插入 $e_{\text{head}}$ 之前，无需空等剩余 $\Delta_{\text{hold}}$ 即刻 `0` 等待冲刷出队！）；
     3. **容量安全阀**：队列深度超过 `64` 条时立即冲刷最老事件防积压。

### 4.3 Windows 高权窗口 / UAC 安全桌面下 `MiDisplayInputService` 双盘定序零重零漏协议

当 `activeFocusHostId == Win` 且前台处于**管理员高权窗口（UIPI）**或 **UAC / PIN 安全桌面（`Winlogon`）**时，`MiDisplay.exe` 依赖 `MiDisplayInputService`（`LocalSystem + TokenUIAccess=1`）转发钩子并代执行 `SendInput`。为在异步命名管道（`\\.\pipe\MiDisplayInputService_S<N>`）跨越「单盘 `0 ms` 直通 ↔ 双盘共现拦截定序」切换瞬间**彻底杜绝按键重复（Double-Type）与漏吞（Dropped-Key）**，规定以下精确协同契约：

1. **单一钩子宿主互斥律**：当 `InputServiceClient` 已连接且 `hookRelayEnabled == true` 时，`SoftKvmEngine::SyncHookInstallation` 严禁在 `MiDisplay.exe` 进程内重复挂载 `WH_KEYBOARD_LL` / `WH_MOUSE_LL`，100% 由 `InputHelperRuntime::HookThread` 担任唯一钩子源。
2. **`UpdateCapturePolicy` 扩展策略位与 `HookEvent` 已放行因果标记**：
   - 在 `InputService::UpdateCapturePolicyPayload`（见第 7.2 节）的 `policyFlags` 中定义：
     - `kPolicySwallowLocalKeysForMerge = 0x01`（当 `state == PooledLocalFocus` 且远端键盘在过去 `500 ms` 内活跃时由 `SoftKvmEngine` 置 `1`，退回单盘态后置 `0`）；
     - `kPolicySwallowLocalMouseForPeerLease = 0x02`（见第 3.3.2 节）。
   - 在 `InputService::HookEvent::flags` 中定义因果位 **`kHookEventFlagAlreadyPassedThrough = 0x80000000u`**：
     - 当 `InputHelperRuntime` 处于 `PooledLocalFocus` 且 `kPolicySwallowLocalKeysForMerge == 0`（单盘直通态）时，捕获到本机物理按键（`dwExtraInfo != 0x4D494453ULL` 且未命中 Toggle / `3×Esc`）：
       - 钩子线程**不吞事件**（返回 `CallNextHookEx` 让高权/UAC 窗口 `0 ms` 原生收键），**同时**向 `HookEventRingBuffer` 推入带 **`flags |= kHookEventFlagAlreadyPassedThrough`** 与 `timestampUs = QpcNowUs()` 的 `KeyDown/KeyUp` 事件；
       - `SoftKvmEngine` 收到带 `kHookEventFlagAlreadyPassedThrough` 的 `HookEvent` 后，**仅更新 `lastKeyArrivalMonoUs[Local]` 与 `perSourceKeys[Local]` 位图，绝不推入 `UnifiedKeyMergeQueue` 二次注入（`100%` 零重复字符）**！
     - 当 `kPolicySwallowLocalKeysForMerge == 1`（双盘共现定序态）生效后，`InputHelperRuntime` 捕获到本机物理按键时：
       - 钩子线程**直接 `return 1` 吞掉原始按键**，并向 `HookEventRingBuffer` 推入**不带** `kHookEventFlagAlreadyPassedThrough`（位为 `0`）且携带精确 `timestampUs = QpcNowUs()` 的 `KeyDown/KeyUp` 事件；
       - `SoftKvmEngine` 见 `kHookEventFlagAlreadyPassedThrough == 0`，将其推入 `UnifiedKeyMergeQueue` 与远端 Mac 按键严格排序，出队后经 `InputServiceClient::SubmitInjectBatch` 由 `InputHelperRuntime::InjectThread` 在当前高权/UAC 桌面上注入带 `dwExtraInfo = 0x4D494453ULL` 的 `SendInput`（**`100%` 零漏吞，即使在 `< 80 μs` 管道策略切换飞行窗口内亦因逐事件自描述标志而绝对无竞态！**）。

### 4.4 双键盘独立按键集合与修饰键逻辑并集（`PerSourceKeyTracker`）

为支持「一把键盘按住修饰键、另一把键盘敲字母/功能键」并根除跨屏或松键掐断 Bug，焦点端独立维护双源按键状态机 `PerSourceKeyTracker`：

```text
heldKeys[Local]  : BitSet256 (USB HID Usage 0x00..0xFF)
heldKeys[Remote] : BitSet256 (已映射为本机等效修饰键后的 USB HID Usage 0x00..0xFF)
injectedOsState  : BitSet256 (当前已向本机 OS 维持在 Down 态的逻辑并集状态)
```

1. **修饰键（`0xE0..0xE7`）逻辑或门（OR-Gate）引用计数规则**：
   - **按下（`isDown == true`）**：置位 `heldKeys[src].set(hid)`。若此前 `injectedOsState.test(hid) == false`，向 OS 注入 `ModifierDown(hid)` 并置位 `injectedOsState.set(hid)`；若另一把键盘早已按住同一修饰键（`injectedOsState.test(hid) == true`），不重复发多余物理修饰边沿，仅保持并集标志有效。
   - **松开（`isDown == false`）**：清除 `heldKeys[src].clear(hid)`。**仅当 `heldKeys[Local].test(hid) == false && heldKeys[Remote].test(hid) == false`（双端键盘均已松开该修饰键）时**，才向 OS 注入 `ModifierUp(hid)` 并清除 `injectedOsState.clear(hid)`！
   - **合成事件 Flags 并集**：在 macOS 注入任意键鼠 `CGEvent` 时，调用 `HidKeyMap.synthesizeEventFlags` 的输入修饰键集合恒取 `heldModifiers(Local) ∪ heldModifiers(Remote)`（确保例如 Mac 键盘按住 `Shift`、Win 键盘敲 `'a'` 时，注入的 `'a'` `CGEvent.flags` 必含 `.maskShift`，输出大写 `'A'`；且任一盘先松开 `Shift` 时另一盘仍按住的 `Shift` 持续有效）。
2. **普通主键（`0x04..0xDF`）双盘重叠敲击规则**：
   - 若盘 A 按住 `'a'` 未松、盘 B 又按下 `'a'`：置位 `heldKeys[B].set(0x04)` 并正常注入一次新的 `KeyDown(0x04)` 触发字符输入；当盘 A 松开时因 `heldKeys[B]` 仍为 `1`，可延后至最后一个源松开时发送最终物理 `KeyUp(0x04)`（或配对释放），绝不残留孤儿按下态。
3. **全量与分源精准 `KeyUp Sweep`**：
   - **对端收到 `0x33 KvmKeyUpSweep` 或网络闪断**：仅针对 `heldKeys[Remote]` 清零，并对其中在 `heldKeys[Local]` 中**未被本机物理按住**的键（`heldKeys[Remote] \ heldKeys[Local]`）注入 `KeyUp`，保留本机用户正按住的物理键不受干扰！
   - **共享光标越界切换 `activeFocusHostId`、Toggle OFF 或 `3×Esc`**：先冲刷或丢弃 `UnifiedKeyMergeQueue`，再对 `injectedOsState ∪ heldKeys[Local] ∪ heldKeys[Remote]` 执行全量 `KeyUp`（全部打 `0x4D494453` 标签）并清零全部位图，实现 **`100%` 零按键粘滞**。

---

## 5. 线协议扩展与跨语言黄金测试向量（Golden Test Vectors）

所有 Soft KVM 线协议报文承载于 `PeerLink` **TCP Control 通道（端口 `49528`，`TCP_NODELAY = 1`，`IPTOS_LOWDELAY`）** 的 **12 字节大端明文帧头（`PeerFrameHeader` / `PlainFrame`）** 之内（注：`0x40–0x46` 已由跨设备音频混合器占用，Soft KVM 严格使用 `0x01–0x02` 与 `0x30–0x36`）：

```text
12-Byte PeerFrameHeader (Big-Endian, Verified in PeerProtocol.swift:544 & PeerProtocol.h:741):
Offset  Size   Type        Field        Value for Soft KVM Control Frames
0..3    4 B    uint32_be   payloadLen   Byte length of payload following this 12-byte header
4       1 B    uint8       msgType      0x01..0x02 or 0x30..0x36
5       1 B    uint8       flags        0x00
6..7    2 B    uint16_be   streamId     0x0000 (Control stream)
8..11   4 B    uint32_be   seqLow32     Monotonic per-channel frame counter (1..UInt32.max)
```

### 5.1 操作码全景与 v1 / v2 无感能力协商

| 操作码 | 枚举名（Swift / C++） | 负载格式 | 版本状态 | 核心用途与向后兼容策略 |
| :---: | :--- | :--- | :---: | :--- |
| **`0x01`** | `.heartbeatPing` / `HeartbeatPing` | UTF-8 JSON | 扩展可选键 | 新增可选 `kvmSymVer: 2` 与 `t1MonoUs: Int64`；旧端自动忽略未知键 |
| **`0x02`** | `.heartbeatPong` / `HeartbeatPong` | UTF-8 JSON | 扩展可选键 | 新增可选 `kvmSymVer: 2`、`t1MonoUs`、`t2MonoUs`、`t3MonoUs`；收到 `kvmSymVer >= 2` 即置位会话标志 `peerSupportsSymmetricV2 = true` |
| **`0x30`** | `.kvmCrossEnter` / `KvmCrossEnter` | UTF-8 JSON | 扩展可选键 | 对称焦点跨屏移交（`PooledLocalFocus -> PooledRemoteFocus`）；新增可选 `unifiedTsUs`（双端同跨对撞裁决）、`leaseOwnerHostId`、`heldButtonsMask` |
| **`0x31`** | `.kvmCrossLeave` / `KvmCrossLeave` | UTF-8 JSON | 兼容保留 + 可选键 | 兼容 v1 返回及反向挂起拖拽（`0x2B` + `0x31`）焦点归还；新增可选 `unifiedTsUs`、`leaseOwnerHostId` |
| **`0x32`** | `.kvmInputBatch` / `KvmInputBatch` | **Big-Endian Binary** | 按位切换 v1 / v2 | `peerSupportsSymmetricV2 == false` 时发标准 v1（`8 + 12N` 字节）；`true` 时置 `0x0008` 标志附带 `20 + 4N` 字节微秒时标与租约尾部 |
| **`0x33`** | `.kvmKeyUpSweep` / `KvmKeyUpSweep` | UTF-8 JSON | 不变 | 通知对端立即释放远端源已按下的全部键与非拖拽鼠标键 |
| **`0x34`** | `.kvmControlSync` / `KvmControlSync` | UTF-8 JSON | 扩展可选键与 Action | 对称 LWW Toggle / Cursor Lock 同步（`crossing_mode_sync`）、租约归属广播（`motion_lease_sync`）、权威回报率广播（`polling_rate_sync`）、紧急退出（`emergency_reclaim`）、切源焦点移交（`switch_focus_handoff`） |
| **`0x35`** | `.kvmClockSync` / `KvmClockSync` | **Big-Endian Binary (`25 B`)** | **v2 新增** | 微秒级四时间戳乒乓时钟校准（仅在 `peerSupportsSymmetricV2 == true` 后发送；未知 `msgType` 在旧端亦安全跳过不掉线） |
| **`0x36`** | `.kvmEdgeGlow` / `KvmEdgeGlow` | 大端二进制，8–518 字节 | 可选，旧端忽略 | 仅提示对侧预亮位置和强度，独立于输入、焦点移交和校准光标 |

### 5.2 二进制报文精确字节布局（`0x35`、`0x36` 与 `0x32 v2`）

#### 5.2.1 `0x35 KvmClockSync`（定长 `25` 字节大端二进制负载）
```text
Offset  Size   Type        Field        Description
0       1 B    uint8       kind         0x00 = Ping (Initiator -> Responder)
                                        0x01 = Pong (Responder -> Initiator)
1..8    8 B    int64_be    t1MonoUs     Initiator send monotonic timestamp (μs)
9..16   8 B    int64_be    t2MonoUs     Responder socket-recv monotonic timestamp (μs; 0 in Ping)
17..24  8 B    int64_be    t3MonoUs     Responder socket-send monotonic timestamp (μs; 0 in Ping)
```

#### 5.2.2 `0x32 KvmInputBatch`（v1 兼容头 + 记录区 + v2 可选微秒时标尾部）

- **前 `8` 字节 Batch Header（Big-Endian）**：
  - `[0..3] uint32_be sessionId`
  - `[4..5] uint16_be eventCount`（`N`，`0 <= N <= 128`）
  - `[6..7] uint16_be batchFlags`：
    - `0x0001` = `kBatchFlagKeepalive`（空保活包）
    - `0x0002` = `kBatchFlagSwapCmdCtrl`（允许接收端对跨 OS 修饰键应用 `ApplyPeerModifierMap`）
    - `0x0004` = `kBatchFlagCrossingArmedOnRemote`（`poolMode == .pooledOpen`，接缝允许返回/穿越）
    - **`0x0008` = `kBatchFlagHasTimingTrailer`（v2 新增：指示紧随 `N` 条 12B 记录之后存在 `20 + 4N` 字节微秒时标尾部）**
    - **`0x0010` = `kBatchFlagMotionLeaseClaim`（v2 新增：指示本批次声明或续期发送端 `MotionLease`，起点为 `leaseStartUnifiedTsUs`）**
    - **`0x0020` = `kBatchFlagSenderClockSynced`（v2 新增：指示发送端已完成至少 1 组 `0x35` 校准，`baseUnifiedTsUs` 与 `leaseStartUnifiedTsUs` 已处于权威统一时间轴；若为 `0`，则填发送端原始 `monoUs`，由接收端用自身 `-Δθ` 换算）**
    - **`0x0040` = `kBatchFlagRawUnscaledMouseDelta`**，仅在原生 v2 中表示本批次的相对移动使用未缩放传感器计数。它是 `0x32` 负载内的标志位，与控制通道操作码和 Rust v3 actor 报文相互独立。
- **中部 `N × 12` 字节 Event Records（与 v1 `100%` 逐字节一致）**：
  `[0: uint8 kind (1=MoveRel, 2=Button, 3=Wheel, 4=Key)][1: uint8 argU8][2..3: uint16_be code][4..7: int32_be valX][8..11: int32_be valY]`。
- **尾部 `20 + 4 × N` 字节 Timing & Lease Trailer（仅当 `(batchFlags & 0x0008) != 0` 时存在）**：
  ```text
  TrailerOffset  AbsOffset        Size    Type         Field                  Description
  0..7           8 + 12N          8 B     int64_be     baseUnifiedTsUs        Batch 基准校准微秒时间戳（N>0 时为第 0 条事件时间戳）
  8..15          16 + 12N         8 B     int64_be     leaseStartUnifiedTsUs  当前 MotionLease 起动校准微秒时间戳（无租约填 0）
  16..19         24 + 12N         4 B     uint32_be    firstSourceSeq         第 0 条事件的发送端单调序号；第 i 条序号 = firstSourceSeq + i
  20..20+4N-1    28 + 12N + 4*i   4*N B   uint32_be[]  relOffsetUs[0..N-1]    第 i 条事件相对 baseUnifiedTsUs 的非负微秒偏移
  ```
  - **解码长度严格校验**：
    - 当 `(batchFlags & 0x0008) == 0` 时：要求 `payloadLen == 8 + 12 * N`（现有 56/57 套单测零改动全绿）；
    - 当 `(batchFlags & 0x0008) != 0` 时：要求 `payloadLen == 28 + 16 * N`（例如单键按下 `N = 1` 时负载仅 `44` 字节）。

#### 5.2.1 跨屏鼠标速度协商

`TopologyHello` 中的以下字段全部可选。接收端忽略不识别的字段。

| 字段 | 值 | 用途 |
|---|---|---|
| `rawUnscaledMouseDeltaSupported` | Bool | 当前连接的对端能够接收并缩放原始位移 |
| `systemMouseSpeedScale` | Double，正有限数 | 仅作源主机速度标记，不参与再次乘算 |
| `crossMouseSpeedScale` | Double，0.25 至 2.00 | 配对共享倍率，精度 0.01 |
| `crossMouseSpeedUpdatedAtMs` | Int64 | 用户编辑时的对齐时间戳，须比本地已知版本新 |
| `crossMouseSpeedUpdatedBy` | String | 修改方主机 ID，必须是本配对的任一主机 |

未设置倍率时本机默认 1.00，省略末三项。一次设置须同时发送末三项。按时间戳再按主机 ID 的字典序取较新值，收到后持久化，不重写版本、不回传。按本机和配对端 ID 隔离配置。重新连接必须重新获知对端能力。

仅在对端本次连接已声明支持，且发送源确实取得未缩放硬件增量时，发送方才置 `0x0040`。例如同时声明租约且带同步时标时，标志为 `0x0078`，同条件旧式移动为 `0x0038`。不改变报文长度。同批次内不得混用两种移动单位。Windows 当前以系统光标差分发送，继续保留旧格式。接收端按标志逐批判断，只有相对移动参与缩放。旧式增量、按钮、滚轮与绝对定位保持原值。

Windows 在注入线程用双精度分轴保留舍入余量，在倍率或会话改变、绝对定位、切回旧式增量、静止 250 ms 后重置。GPUI 快照的 `mouse_speed` 和 `source_mouse_speed` 为 25–200 的百分数，命令为 `Op::Setting(0, "peer.mouse_speed", value)`。例如源标记 0.6875 对应 69，默认倍率 100 仍独立于该标记。

#### 5.2.3 `0x36 KvmEdgeGlow` 接缝预亮

使用 Control 通道，`flags = streamId = 0`。负载依次为版本号（1）、强度（1–255）、出口方向（右 0、左 1、上 2、下 3）、保留位（0）、重叠区内的位置（大端 UInt16，0–65535）、源和目标显示器键的 UTF-8 字节数（各 1–255），最后按顺序写入两个键。除位置和键外，各字段均占一个字节。熄灭帧固定为 `01 00 00 00 00 00 00 00`。

仅在允许跨屏且未校准时，光标所在端发送最新位置。每秒最多约 60 帧，停留时每 150 ms 刷新一次，发送忙时可丢弃，无需确认。对端按反向显示器对和入口方向匹配实际接缝，映射到自己的重叠区，以来源强度的 57% 显示，不回传。

跨过接缝时，两端辉光从最后的位置和强度原地淡出约 140 ms，指针立即移交。落地后继续向屏内移动时保持熄灭，离开 28 DIP 感应区、切换到其他接缝或向接缝折返至少 2 DIP 后恢复预亮。超时 450 ms、非跨缝的焦点切换、锁定或断线时立即清除。校准聚光沿用 `0x15` 的物理坐标。

### 5.3 JSON 控制报文扩展规范（`0x34` / `0x30` / `0x01–0x02`）

#### 5.3.1 `0x34 KvmControlSync` 扩展字段
在保留全部现网字段（`sessionId`, `action`, `targetDisplayKey`, `controllerHostId`, `roleUpdatedAtMs`, `crossingActive`, `cursorLockedOnPeer`, `reason`, `epochMs`, `pollingHz`）的基础上，新增以下**可选字段**（缺省时为 `nil` / `std::nullopt`）：
- `kvmSymVer: Int?`（固定填 `2`）
- `writerHostId: String?`（发出本次 LWW 状态变更的主机 36 字符小写 UUID）
- `initiatorHostId: String?`（本轮开启合体态的发起主机 UUID）
- `activeFocusHostId: String?`（当前唯一可见共享光标所在焦点主机 UUID；Toggle OFF 时为 `""`）
- `leaseOwnerHostId: String?`（用于 `action == "motion_lease_sync"` 或 `crossing_mode_sync` 同步当前鼠标运动锁持有者）
- `leaseStartUnifiedTsUs: Int64?`（当前鼠标运动锁起动校准时间戳）

新增 `action` 常量：`kControlActionMotionLeaseSync = "motion_lease_sync"`（焦点端本机物理鼠标从静止获锁或赢下抢占时发给非焦点端，令非焦点端在 `150 ms` 内无需白发跨网鼠标包）。旧 `action == "role_sync"` 在接收端保留为空操作（No-op）以兼容旧版本对端。

### 5.4 跨语言黄金测试向量（Golden Test Vectors — Swift & C++20 单测必须逐字节断言）

Mission 6 Wave 1 的 `macos/Tests/SoftKvmTests.swift` 与 `windows/tests/SoftKvmTests.cpp` **必须同时硬编码并断言以下 3 组黄金向量**：

#### Golden Vector 1：`0x35 KvmClockSync` Pong 完整帧（12B 帧头 + 25B 负载 = 37 字节）
- **输入语义**：`seqLow32 = 42`，`kind = 1 (Pong)`，`t1MonoUs = 1_000_000_000`，`t2MonoUs = 1_500_000_220`，`t3MonoUs = 1_500_000_240`；本机在 `t4MonoUs = 1_000_000_460` 收到该帧。
- **12B `PeerFrameHeader` Hex**：
  `00 00 00 19 35 00 00 00 00 00 00 2A`
- **25B `KvmClockSync` Payload Hex**：
  `01 00 00 00 00 3B 9A CA 00 00 00 00 00 59 68 2F DC 00 00 00 00 59 68 2F F0`
- **校准数学期望断言**：
  - $\text{rtt} = (1{,}000{,}000{,}460 - 1{,}000{,}000{,}000) - (1{,}500{,}000{,}240 - 1{,}500{,}000{,}220) = \mathbf{440\,\mu\text{s}}$；
  - $\theta = \lfloor ((1{,}500{,}000{,}220 - 1{,}000{,}000{,}000) + (1{,}500{,}000{,}240 - 1{,}000{,}000{,}460)) / 2 \rfloor = \mathbf{+500{,}000{,}000\,\mu\text{s}}$；
  - $\varepsilon = \text{clamp}(\lfloor 440 / 2 \rfloor, 250, 4000) = \mathbf{250\,\mu\text{s}}$。

#### Golden Vector 2：`0x32 KvmInputBatch v2` 带时标与租约尾部完整帧（`N = 2`，总负载 `60` 字节）
- **输入语义**：
  - ` PeerFrameHeader`：`payloadLen = 60 (0x3C)`, `msgType = 0x32`, `flags = 0`, `streamId = 0`, `seqLow32 = 108 (0x6C)`；
  - `BatchHeader`：`sessionId = 0x00010007 (65543)`, `eventCount = 2`, `batchFlags = 0x003E`（`SwapCmdCtrl | CrossingArmedOnRemote | HasTimingTrailer | MotionLeaseClaim | SenderClockSynced`）；
  - `Event[0]`：`MouseMoveRelative` (`kind=1, argU8=0, code=0, valX=+12, valY=-5`)，`relOffsetUs[0] = 0`；
  - `Event[1]`：`KeyEvent` (`kind=4, argU8=0x01 [Down], code=0x0004 ['a'], valX=0, valY=0`)，`relOffsetUs[1] = 350`；
  - `TimingTrailer`：`baseUnifiedTsUs = 2_400_500_000`, `leaseStartUnifiedTsUs = 2_400_500_000`, `firstSourceSeq = 1024`。
- **12B `PeerFrameHeader` Hex**：
  `00 00 00 3C 32 00 00 00 00 00 00 6C`
- **60B `0x32 v2` Payload Hex（分段对齐）**：
  ```text
  BatchHdr (8B) : 00 01 00 07 00 02 00 3E
  Event 0  (12B): 01 00 00 00 00 00 00 0C FF FF FF FB
  Event 1  (12B): 04 01 00 04 00 00 00 00 00 00 00 00
  Trailer  (28B): 00 00 00 00 8F 14 B9 20
                  00 00 00 00 8F 14 B9 20
                  00 00 04 00
                  00 00 00 00
                  00 00 01 5E
  ```
- **解码期望断言**：`Event[0]` 恢复 `unifiedTsUs == 2_400_500_000, sourceSeq == 1024, dx == 12, dy == -5`；`Event[1]` 恢复 `unifiedTsUs == 2_400_500_350, sourceSeq == 1025, hid == 0x0004, isDown == true`。

#### Golden Vector 3：`0x34 KvmControlSync` 对称合体开启 JSON 负载
```json
{
  "sessionId": 19,
  "action": "crossing_mode_sync",
  "targetDisplayKey": "",
  "crossingActive": true,
  "cursorLockedOnPeer": false,
  "reason": "toggle_on",
  "epochMs": 1766047512340,
  "pollingHz": 1000,
  "kvmSymVer": 2,
  "writerHostId": "b8c4e1a0-72f1-4d9a-9c10-001122334455",
  "initiatorHostId": "b8c4e1a0-72f1-4d9a-9c10-001122334455",
  "activeFocusHostId": "b8c4e1a0-72f1-4d9a-9c10-001122334455"
}
```
- **双端收敛断言**：当 `a111...`（Mac）收到上述来自 `b8c4...`（Windows）的 `0x34` 报文且 `1766047512340 > localPoolEpochMs` 时，Mac 立即将 `activeFocusHostId` 设为 `b8c4...`，保存 Mac 当前光标坐标后隐藏并停泊 Mac 光标，直接从 `Locked` 一步切入 `PooledRemoteFocus`！

---

## 6. 双向文件拖拽（`0x2B`）、光标锁定、`3×Esc`、权威回报率、校准模式与极简 UI 改造清单

### 6.1 四象限全对称跨设备文件拖拽（`0x2B` / `0x2C` 零角色门控路由）

在单共享光标 + 双鼠标池化下，用户可能用 **Mac 鼠标** 或 **Windows 鼠标**，将文件从 **Mac 拖向 Windows** 或从 **Windows 拖向 Mac**，共构成 `2 × 2 = 4` 种物理组合。现网双端**均已完整实现**了正向源端延迟拖拽（`DeferredSourceDrag`）与反向远端挂起拖拽（`SuspendedReverseSourceDrag` + `ReverseInboundDrag`），唯一的阻塞点是硬编码了 `role == Controller` 路由门控！

#### 6.1.1 现网两处致命角色门控根因与精确修复
1. **Windows [`SoftKvmEngine.cpp:7525-7555`](../windows/SoftKvmEngine.cpp)（`Engine::HandleDragSessionSync`）**：
   - *现网 Bug*：第 `7527` 行写死 `if (m_impl->config.role == KvmRole::Controller)`，无条件吞下所有 `0x2B(action == "enter")` 报文（置 `handled = true`），导致当某端曾被视为 `Controller` 时，对端正向拖入该端的文件会话永远无法落入 [`AppState.cpp:7205-7233`](../windows/AppState.cpp) 的 `ClipboardAndFileSync` 正向接收器！
   - *精确对称修复*：彻底删除 `config.role` 判断，改为**基于本机物理左键是否正在远端会话中按住拖拽（`reverseInboundEligible`）** 的精确状态谓词：
     ```cpp
     // 仅当本机物理鼠标左键在远端焦点会话中按住不放并将远端文件拖回本机时，才属于 ReverseInboundDrag；
     // 否则（对端物理鼠标把对端文件正向跨入本机），返回 false 交由 AppState -> ClipboardAndFileSync 处理！
     bool const isReverseDragBackToLocal =
         (m_impl->sm.State() == KvmState::PooledRemoteFocus && m_impl->physicalLeftDownInRemote)
         || (m_impl->sm.State() == KvmState::PooledLocalFocus
             && m_impl->physicalLeftDownInRemote
             && (nowMs - m_impl->lastInboundFocusReturnMs) <= 500);
     ```
2. **macOS [`SoftKvmController.swift:526-570`](../macos/Sources/App/SoftKvmController.swift)（`handleIncomingReverseDragSync`）**：
   - *现网 Bug*：第 `545` 行晚到兜底写死 `else if effectiveRole == .controller, (stateMachine.state == .armedLocal || stateMachine.state == .locked)`。
   - *精确对称修复*：删除 `effectiveRole == .controller`，改为 `else if isLocalPhysicalLeftHeldFromRemoteSession, (stateMachine.state == .pooledLocalFocus || stateMachine.state == .locked)`；同时在 `ClipboardSyncController` 分发 `0x2B(enter)` 时按同一谓词区分 `ReverseInboundDrag` 与常规正向 `activeInboundDragSession`。

#### 6.1.2 `2 × 2` 四象限双向拖拽全路径验证表

| 操控鼠标 | 拖拽方向 | 源端（文件所在机）状态机 | 目标端（落点机）状态机 | 线协议时序 |
| :--- | :--- | :--- | :--- | :--- |
| **Mac 物理鼠** | **Mac → Win** | Mac `DeferredSourceDragStateMachine`（Finder 拖拽停泊至菜单栏安全点 `(minX+2, minY)`） | Win `ClipboardAndFileSync` 正向接收（`CursorPortalOverlay::ShowArmedDrag` 浮标） | `0x30 CrossEnter` → `0x2B(enter)` → 松左键 `0x2C DragDropCommit` → Bulk `0x25..0x29` 拉流 |
| **Win 物理鼠** | **Win → Mac** | Win `DeferredSourceDragCoordinator`（Explorer OLE 拖拽停泊至 `rcWork` 右上安全角） | Mac `ClipboardSyncController` 正向接收（Smoked Obsidian 拖拽光环浮标） | `0x30 CrossEnter` → `0x2B(enter)` → 松左键 `0x2C DragDropCommit` → Bulk `0x25..0x29` 拉流 |
| **Mac 物理鼠** | **Win → Mac** | Win `SuspendedReverseSourceDrag`（注入左键不松开，停泊安全角） | Mac `ReverseInboundDragStateMachine`（EventTap 改写 `.leftMouseDragged -> .mouseMoved` 防桌面误框选） | `0x2B(enter)` → `0x31/0x30` 焦点回 Mac → 松物理左键 `0x2B(commit_source_cancel)` + Bulk 拉流 |
| **Win 物理鼠** | **Mac → Win** | Mac `SuspendedReverseSourceDragStateMachine`（注入左键不松开，停泊安全角） | Win `ReverseInboundDragCoordinator`（`WH_MOUSE_LL` 吞物理左键抬起并触发目标落点投递） | `0x2B(enter)` → `0x31/0x30` 焦点回 Win → 松物理左键 `0x2B(commit_source_cancel)` + Bulk 拉流 |

### 6.2 光标锁定（Cursor Lock）、`3×Esc` 紧急释放、权威鼠标回报率与实屏校准

1. **对称光标锁定（Cursor Lock：`PooledOpen ↔ PooledCursorLocked`）**：
   - **触发入口**：① 双端托盘右键菜单第 2 颗快捷胶囊（合体开启时常驻显示 **`"锁定当前屏"`**，锁定时显示 **`"解锁跨屏边"`**）；② 键盘快捷键 **`⇧ Shift + Toggle快捷键`**（当用户自定义 Toggle 快捷键本身未含 `Shift` 时自动派生，如默认 Mac `⌃+⇧+⌘+K` / Windows `Ctrl+Alt+Shift+K`）。
   - **锁定态行为**：保持当前唯一共享光标停留在 `activeFocusHostId` 屏幕（无论该屏是 Mac 还是 Windows），双端两只鼠标与两把键盘继续 `100%` 池化操控该屏幕，但**完全冻结共享接缝越界检测与边缘冰川青辉光**（全屏 FPS/MOBA 游戏或屏幕边缘滚动条操作绝不误跨屏）；再次触发即刻恢复自由跨屏，或按 Toggle 快捷键 / `3×Esc` 直接退回双机独立 `Locked` 态。
2. **任意一端 `3×Esc` 紧急释放回退**：
   - 在 `800 ms` 滑动窗口内，**任意一端**物理键盘连续按下 `3` 次非连发 `Esc`（`isRepeat == false`）：
     - Windows 在普通桌面、高权窗口及 UAC / `Winlogon` 安全桌面（经 `InputHelperRuntime` `ControllerHookPolicyEngine::OnKey`）均全时生效；
     - macOS 在 `.cghidEventTap` 顶层全时生效；
     - 触发后立即清空 `UnifiedKeyMergeQueue`、释放双端 `PerSourceKeyTracker` 与鼠标按键、取消任何挂起拖拽、解除 `CGAssociate(0)` / `ClipCursor` / `CursorParkingShieldHwnd`，广播 `0x33` + `0x34(emergency_reclaim)` 令双端一致退回独立 `Locked` 态。
3. **状态栏 / 设置页鼠标回报率（`1000 / 500 / 250 Hz`）动态权威展示**：
   - 移除 `effectiveRole == .controller` 广播门控（[`SoftKvmController.swift:4191`](../macos/Sources/App/SoftKvmController.swift)、[`SoftKvmEngine.cpp:2416`](../windows/SoftKvmEngine.cpp)）：
     - 当处于合体态且某端正作为远端外设汇入源（`state == PooledRemoteFocus && leaseOwner == localHostId`）跨网发包时，该发送端即为权威 `pollingHz` 源，档位变化时立即发送 `0x34 polling_rate_sync`，双端设置页协同状态栏同步展示该实测权威 `pollingHz`；
     - 当由焦点机本机物理鼠直控或处于 `Locked` 待命态时，展示本机 `AdaptivePollingRateController` 实时评估的当前链路就绪档位（有线 `1000 Hz` / 低延迟 5GHz Wi-Fi `500 Hz` / 常规 Wi-Fi `250 Hz`）。
4. **实屏标尺校准模式（`ScreenCalibrationController` / `ScreenCalibrationOverlay`）去角色化**：
   - 移除 `SoftKvmCalibrationPolicy.resolveActiveDriverHostId` 的 `persistentRole` 参数与 [`AppState.cpp:9753-9761, 9862-9881`](../windows/AppState.cpp) 的 `KvmRole` 分支：
     - 合体态下启动校准：优先取当前活跃 `MotionLease` 持有端，若无活跃租约则取当前 `activeFocusHostId`；
     - `Locked` 独立态下启动校准：直接取**用户点击「校准屏幕」按钮的那台本机 `localHostId`** 为 `activeDriverHostId`！
   - 将 `calibrationRoleOverride` 替换为布尔属性 `calibrationIsDriver: Bool`（`localHostId == activeDriverHostId`），校准期间临时开启自由接缝穿越，单按 `Esc` 或点击「完成校准」保存物理毫米偏移后无损恢复校准前的 `Locked` 或 `Pooled` 会话状态。

### 6.3 极简 UI 与文案改造清单（严格遵循 `DESIGN.md` 单色 Liquid Glass 规范）

> [!NOTE]
> 所有 UI 改动严格遵守根目录 [`DESIGN.md`](../DESIGN.md)：内容卡片层使用不透明/微透 `surface`（浅 `#FFFFFF @ 0.92` / 深 `#1F1F24 @ 0.92`），仅悬浮胶囊与 N2 HUD 使用 Liquid Glass；**全局严禁出现 `#0071E3` / `#007AFF` 蓝色或任何 Emoji**，分段选中与主操作一律采用 `Ink`（`#111114` / 深色高对比浅墨），在线点维持 `≤ 2%` `Jade`（`#1A9E6F`）。

| 平台与文件 | 现网不对称 UI / 文案 | 对等无主从改造规格 |
| :--- | :--- | :--- |
| **macOS 设置页**<br>[`PeerSettingsView.swift:1150-1205`](../macos/Sources/App/PeerSettingsView.swift) | `SynergyControlsCard` 第 2 行渲染 `"设备角色"` `[主控 \| 被控]`；当 `role == .controlled` 时隐藏 `"穿越快捷键"` 行，且缺少 `"切源自动跟随焦点"` 开关 | 1. **彻底删除 `"设备角色"` 分段行**；<br>2. **常驻显示 `"穿越快捷键"` 录制行**（默认 `⌃⌘K`）；<br>3. **常驻显示 `"切源自动跟随焦点"` 开关行**（绑定 `Config.softKvmSwitchFocusFollow`，与 Windows 设置页完全对等） |
| **Windows 设置页**<br>[`SettingsWindow.cpp:7567-7605, 7764-7798, 8488`](../windows/SettingsWindow.cpp) | 渲染 `m_kvmRoleSegment` `[主控 \| 被控]`；当 `role == Controlled` 时通过 `controllerOnlyRows` 折叠 `"穿越快捷键"` 与 `"切源自动跟随焦点"` | 1. **彻底删除 `"设备角色"` 行与 `CommitKvmRole`**；<br>2. 移除 `controllerOnlyRows` 折叠逻辑，**`"穿越快捷键"`（默认 `Ctrl+Alt+K`）与 `"切源自动跟随焦点"` 常驻显示** |
| **macOS 托盘与右键菜单**<br>[`MenuBarController.swift:151-155, 814-837`](../macos/Sources/App/MenuBarController.swift) | Tooltip 仅 `.controller` 显示快捷键提示；右键弹窗仅 `role == .controller` 显示跨屏胶囊，且第 2 胶囊文案为 `"收回光标至主控端"` | 1. Tooltip 在双端统一显示 `"MiDisplay · 跨屏已激活（<快捷键>）"`；<br>2. 只要 `pairedPeer != nil` 即常驻显示跨屏胶囊组：胶囊 1 `"开启跨屏"` / `"关闭跨屏"`（`arrow.left.arrow.right`），合体激活时并列显示胶囊 2 **`"锁定当前屏"` / `"解锁跨屏边"`**（`lock` / `lock.open`）；<br>3. 保持托盘图标内部单色 `↔` 在合体激活期（无文件传输进度条时）双端同步 **`700 ms` 闪烁** |
| **Windows 托盘与右键菜单**<br>[`ContextMenuWindow.cpp:966-996`](../windows/ContextMenuWindow.cpp) | `showKvmRow = m_state.kvmIsController && m_state.peerPaired` 在被控端完全隐藏跨屏胶囊行；第 2 胶囊为 `"收回光标"` | 1. `showKvmRow` 改为 `m_state.peerPaired`；<br>2. 胶囊 1 显示 `L"开启跨屏"` / `L"关闭跨屏"`；当 `m_state.kvmCrossingActive` 为真时胶囊 2 显示 **`L"锁定当前屏"` / `L"解锁跨屏边"`** |
| **双端 N2 Liquid Glass 悬浮通知**<br>`SoftKvmController.swift:4071` & `SoftKvmEngine.cpp:121` | 含 `"仅主控端可切换跨屏模式"`、`"已收回光标至主控端"` 等主从角色文案 | 全部升级为对等单色胶囊文案：<br>• 开启：`"MiDisplay 跨屏已激活"` / `"双端键鼠已汇入共享光标"`<br>• 关闭：`"MiDisplay 跨屏已关闭"` / `"双端已恢复独立光标控制"`<br>• 锁屏：`"共享光标已锁定"` / `"已固定在 <屏幕宿主名>"`<br>• 解锁：`"跨屏接缝已解锁"` / `"可自由推过屏幕边缘"`<br>• `3×Esc`：`"已紧急退出跨屏"` / `"已释放全部按键并恢复独立控制"` |

---

## 7. 双端核心数据结构冻结 API 契约、跨进程 POD IPC 与性能预算

> [!IMPORTANT]
> **Wave 2 并行编译防冲突冻结契约**：为确保 Mission 6 Wave 2 中 Windows 引擎小兵（`w2-win-engine-service`）与 Windows UI/AppState 小兵（`w2-win-ui-appstate`）在不共享任何写集文件的前提下合入后 `100%` 一次通过 MSVC / `clang++` 编译，以下核心类型签名与 `TrayProtocol.h` / `InputServiceProtocol.h` 字段契约必须严格按本节冻结实现。

### 7.1 核心纯逻辑类型签名（Wave 1 交付于 `Core` 与 `windows/*.h`）

#### 7.1.1 Swift 端（`macos/Sources/Core/Peer/PeerClockSync.swift` & `macos/Sources/Core/Synergy/SymmetricKvmArbitration.swift`）
```swift
/// 微秒级 16 样本最低 RTT 乒乓时钟同步器
public struct PeerClockSync: Sendable, Equatable {
    public static let windowCapacity = 16
    public static let minEpsilonUs: Int64 = 250
    public static let maxEpsilonUs: Int64 = 4_000
    public static let bootstrapEpsilonUs: Int64 = 2_000

    public private(set) var isSynchronized: Bool = false
    public private(set) var minRttUs: Int64 = 4_000
    public private(set) var peerMinusLocalOffsetUs: Int64 = 0
    public var epsilonUs: Int64 { ... }

    public mutating func recordPong(t1MonoUs: Int64, t2MonoUs: Int64, t3MonoUs: Int64, t4MonoUs: Int64) -> Bool
    public func localToUnifiedUs(_ localMonoUs: Int64, localOs: String, peerOs: String?, localHostId: String, peerHostId: String) -> Int64
}

/// ε 误差窗内异构 Mac 优先（同构小 hostId 优先）严格全序比较器
public enum UnifiedEventPrecedence {
    public static func isHighPriorityHost(localOrEventOs: String, otherOs: String, eventHostId: String, otherHostId: String) -> Bool
    public static func compare(
        tsA: Int64, osA: String, hostIdA: String, seqA: UInt32,
        tsB: Int64, osB: String, hostIdB: String, seqB: UInt32,
        epsilonUs: Int64
    ) -> ComparisonResult
    public static func sortKey(unifiedTsUs: Int64, isPriorityHost: Bool, sourceSeq: UInt32, epsilonUs: Int64) -> (effectiveTsUs: Int64, prioRank: UInt8, seq: UInt32)
}

/// 双鼠标 0ms 乐观获锁 + 150ms / 按键拖拽运动期 100% 互斥仲裁器
public struct MotionLeaseArbiter: Sendable, Equatable {
    public static let idleTimeoutUs: Int64 = 150_000
    public private(set) var holderHostId: String = ""
    public private(set) var leaseStartUnifiedTsUs: Int64 = 0
    public private(set) var lastActivityMonoUs: Int64 = 0
    public private(set) var holderButtonsMask: UInt8 = 0

    public func activeHolder(atMonoUs nowMonoUs: Int64) -> String?
    public mutating func tryAcquireOrContinue(
        candidateHostId: String, candidateOs: String,
        otherHostId: String, otherOs: String,
        eventUnifiedTsUs: Int64, nowMonoUs: Int64,
        buttonsMaskAfter: UInt8, isPhysicalAction: Bool,
        epsilonUs: Int64, raceWindowUs: Int64
    ) -> MotionLeaseDecision
    public mutating func reset()
}

/// 双键盘 500ms 共现检测 + Δ_hold (2~8ms) 微滑窗定序队列 + 双源修饰键并集追踪器
public struct UnifiedKeyMergeQueue: Sendable { ... }
public struct PerSourceKeyTracker: Sendable, Equatable { ... }
```

#### 7.1.2 C++20 端（`windows/PeerProtocol.h`、`windows/SoftKvmProtocol.h`、`windows/SoftKvmEngine.h` 冻结接口）
- 在 `windows/SoftKvmEngine.h` 中：
  - 新增 `void ToggleCursorLock();` 与 `bool IsCursorLockedOnScreen() const noexcept;`；
  - 保留 `void SetLocalRole(KvmRole) noexcept {}` 与 `void SendRoleSyncToPeer() noexcept {}` 为内联空操作兼容桩（标注 `[[deprecated]]` 或注释保留），确保任何过渡调用点零链接错误；
  - `CalibrationSessionSpec` 移除对 `KvmRole` 的强依赖（增加 `bool localIsDriver{ true };`，旧 `roleOverride` 字段若保留则忽略）。

### 7.2 Windows `InputServiceProtocol.h` 与 `TrayProtocol.h` 跨进程二进制契约

1. **`windows/InputServiceProtocol.h`（主进程 ↔ `MiDisplayInputService` Session Helper 命名管道 IPC）**：
   - `RawMouseInput` 与 `RawKeyInput`（纯内存参数结构体）新增 `bool isInjected{ false };`（由 `InputHelperRuntime.cpp` 读取 `(ms->flags & LLMHF_INJECTED) != 0` 与 `(kb->flags & LLKHF_INJECTED) != 0` 填入）。
   - `UpdateCapturePolicyPayload`：利用头部 `FrameHeader::flags`（或 `UpdateCapturePolicyPayload::mode` 编码高半字节策略位 `policyFlags`）传递：
     - `kPolicyFlagSwallowLocalKeysForMerge = 0x0001u`
     - `kPolicyFlagSwallowLocalMouseForPeerLease = 0x0002u`
     *（复用现有 20B `FrameHeader::flags` 传输上述 2 个策略位可保持 `UpdateCapturePolicy` 载荷 `29 + 16*M` 字节长度 `100%` 不变，实现新旧 `MiDisplayInputService.exe` 热升级期零协议长度失配！）*
   - `HookEvent`：保持 **`33` 字节** 精确序列化布局不变——其中 `uint32_t flags` 最高位分配 `kHookEventFlagAlreadyPassedThrough = 0x80000000u`，`uint64_t timestampMs` 在 `FrameHeader::flags` 置 `kFrameFlagMicrosecondTimestamps = 0x0100u` 时直接承载同机 `QpcNowUs()` 微秒计数值！
2. **`windows/TrayProtocol.h`（托盘守护进程 ↔ `--ui` WinUI 3 子进程 `WM_COPYDATA` POD 契约）**：
   - 保持 `static_assert(std::is_trivially_copyable_v<Snapshot>)` 严格成立：
     - 保留 `bool kvmIsController{ true };` 恒填 `true`（兼容过渡）；
     - `bool kvmCursorLockedOnPeer{ false };` 语义泛化为对称的 **「共享光标是否已锁定在当前焦点屏幕（`poolMode == PooledCursorLocked`）」**；
     - 在 `enum class Command : uint32_t` 的 **`Command::Exit` 之前** 新增 `ToggleSoftKvmCursorLock`（严禁插在 `Command::Exit` 之后，且与并行音频分支一样维持 `Command::Exit` 位于枚举最末尾的哨兵不变量！）。

### 7.3 实时线程铁律与延迟 / 资源预算

| 指标维度 | 硬性工程预算 | 实现保障机制 |
| :--- | :--- | :--- |
| **单鼠起动与移动附加延迟** | **`0.00 ms`**（静止首帧乐观直发，零等待窗） | `MotionLease` 乐观获锁 + 前沿即时发送（Leading-Edge Coalescer 首帧直发，后续帧按 `1000/500/250 Hz` 档位微批聚合） |
| **单盘独立打字附加延迟** | **`0.00 ms`** | `> 500 ms` 单盘活跃期内本机键鼠钩子原样放行、远端帧到达即刻注入，完全绕过微滑窗队列 |
| **双盘同敲定序驻留延迟** | 有线 **`2.0 ms`** · 5GHz Wi-Fi **`3.0~4.0 ms`** · 硬上限 **`≤ 8.0 ms`** | $\Delta_{\text{hold}} = \text{clamp}(\text{minRtt}/2 + 1.5\text{ms}, 2\text{ms}, 8\text{ms})$ + 对立源水位超越提前 `0` 等待冲刷 |
| **底层钩子回调耗时上限** | macOS `CGEventTap` / Win `WH_*_LL` / `InputHelperRuntime` **`< 15 μs`** | 钩子内严禁磁盘 I/O、严禁阻塞式 `send()` 或跨进程同步 RPC；所有网络发包异步投递至发送队列，`InputHelperRuntime` 走无锁 1024 槽 SPSC 环形缓冲 |
| **常驻内存增量** | 双端增量 **`< 64 KiB`**（Windows 托盘守护进程维持 `< 14 MiB`） | `PeerClockSync`（16 槽定长数组 `256 B`）、`UnifiedKeyMergeQueue`（64 槽内联缓冲 `~3 KiB`）、`PerSourceKeyTracker`（3 × 256-bit 位图 `96 B`）全部零堆碎片静态内联 |

---

## 8. Mission 6 (`symmetric-kvm`) 并行 Wave 编码执行方案

> [!IMPORTANT]
> 本章为排队在 `--after symmetric-kvm-spec` 后的 **Mission 6（`m-c06e-symmetric-kvm`）** Mission Lead 提供可直接投喂 `herdr-wave-start.sh` 的波次编排蓝图。所有修改路径 `100%` 严格收敛在 `m-c06e-symmetric-kvm` 已登记的写集租约之内（不触碰 `.vcxproj`、不触碰 `ZeroTccCalibrationWorkspaceTests.swift`、不占用 `0x40–0x46` 音频协议号），且同一 Wave 内各 Worker 写集严格两两互斥（$W_i \cap W_j = \emptyset$）。

### 8.1 双端新增与修改文件全量清单

```text
macos/
├── Sources/Core/Peer/
│   ├── PeerClockSync.swift                         # [新增] mach_continuous_time 微秒时基、16 样本最低 RTT 滤波 Δθ 与动态 ε 计算
│   ├── PeerProtocol.swift                          # [修改] 注册 0x35 .kvmClockSync (25B BE 编解码) 及 0x01/0x02 可选微秒字段与 kvmSymVer=2
│   ├── PeerConnection.swift                        # [修改] receiveQueue 零抖动原地秒回 0x35 Pong、连接/合体 8×25ms 突发采样与 250ms 稳态调度
│   └── PeerLinkDiagnostics.swift                   # [修改] 诊断报告移除主从角色标签，改为对称合体状态与时钟同步误差 ε 摘要
├── Sources/Core/Synergy/
│   ├── SymmetricKvmArbitration.swift               # [新增] Mac-First 全序比较算子、MotionLeaseArbiter、UnifiedKeyMergeQueue、PerSourceKeyTracker
│   └── SoftKvmStateMachine.swift                   # [修改] 0x32 v2 时标尾部编解码、去主从对称合体状态机 (Locked/PooledOpen/PooledCursorLocked)、校准策略去角色化（保留 SoftKvmRole 默认参数兼容桩）
├── Sources/Core/
│   └── Config.swift                                # [修改] 保留旧 role 键静默兼容忽略，确保 softKvmSwitchFocusFollow 双端读写对齐
├── Sources/App/
│   ├── SoftKvmController.swift                     # [修改] 全对称 CGEventTap、Win 鼠持锁期 CGAssociate(0)+吞本机鼠与无跳变重绑定、UnifiedKeyMergeQueue 驱动、L545 双向 0x2B 修复、权威回报率同步、对等 N2 文案
│   ├── PeerLinkController.swift                    # [修改] 暴露 PeerClockSync 快照与去角色化 diagnosticSummary
│   ├── ScreenCalibrationController.swift           # [修改] 驱动端解析改为基于活跃租约/焦点或发起点击本机 localHostId
│   ├── PeerSettingsView.swift                      # [修改] 删除「设备角色」分段行，常驻显示「穿越快捷键」与「切源自动跟随焦点」
│   ├── MenuBarController.swift                     # [修改] 移除 role==.controller 门控，双端对等常驻「开启/关闭跨屏」与「锁定当前屏/解锁跨屏边」双胶囊及 700ms ↔ 闪烁
│   └── AppState.swift                              # [修改] 接入 toggleKvmCursorLock 与去角色化状态投影
└── Tests/
    └── SoftKvmTests.swift                          # [修改] 新增 Golden Vectors 1~3、PeerClockSync、Mac-First 比较器、MotionLease 抢占、UnifiedKeyMergeQueue、PerSourceKeyTracker 与对称状态机全套单测

windows/
├── PeerProtocol.h                                  # [修改] 注册 KvmClockSync=0x35、25B 编解码、0x01/0x02 可选微秒键及纯 C++20 PeerClockSync 类
├── SoftKvmProtocol.h                               # [修改] 内聚 UnifiedEventPrecedence、MotionLeaseArbiter、UnifiedKeyMergeQueue、PerSourceKeyTracker、0x32 v2 时标尾部编解码、对等无主从 SoftKvmStateMachine
├── InputServiceProtocol.h                          # [修改] RawMouseInput/RawKeyInput 增加 isInjected，FrameHeader::flags 承载双盘合并/远端鼠持锁吞噬策略位，HookEvent 承载 QPC 微秒时标与 kHookEventFlagAlreadyPassedThrough
├── TrayProtocol.h                                  # [修改] Command::Exit 之前新增 ToggleSoftKvmCursorLock，保持 Snapshot POD 静态断言
├── PeerLink.h / PeerLink.cpp                       # [修改] ctrlReadThread 原地秒回 0x35 Pong、8×25ms 快速收敛与 250ms 稳态时钟探针
├── SoftKvmEngine.h / SoftKvmEngine.cpp             # [修改] 清除 L346/2745/2930 SetCursorPos 无标回退、实现 4×4 CursorParkingShieldHwnd 崩溃安全隐鼠、MotionLease 物理鼠吞噬、UnifiedKeyMergeQueue 定序、L7527 0x2B 双向拖拽修复、权威回报率广播
├── InputServiceClient.h / InputServiceClient.cpp   # [修改] 下发策略位并透传微秒级 HookEvent
├── service/InputHelperRuntime.cpp                  # [修改] 填充 LLMHF_INJECTED/LLKHF_INJECTED 与 QPC 微秒时间戳，实现高权/UAC 桌面物理鼠吞噬及双盘定序 kHookEventFlagAlreadyPassedThrough 零重零漏协同
├── Config.h / Config.cpp                           # [修改] soft_kvm.json 旧 role 字段只读向后兼容忽略
├── AppState.h / AppState.cpp                       # [修改] 去角色化 KvmCanToggle、切源焦点跟随、校准 activeDriverHostId 判定与 ToggleSoftKvmCursorLock 分发
├── SettingsWindow.h / SettingsWindow.cpp           # [修改] 删除 [主控|被控] 分段行与 CommitKvmRole，常驻显示「穿越快捷键」与「切源自动跟随焦点」
├── ContextMenuWindow.cpp                           # [修改] 移除 kvmIsController 门控，双端对等展示「开启/关闭跨屏」与「锁定当前屏/解锁跨屏边」双胶囊
└── tests/
    ├── SoftKvmTests.cpp                            # [修改] 与 macOS 逐字节对齐的 Golden Vectors 1~3、时钟滤波、Mac-First 全序、双鼠租约、双盘定序、四象限拖拽路由单测
    └── InputServiceTests.cpp                       # [修改] 验证高权/UAC 桌面下 PeerLease 吞本机鼠、SetCursorPos(LLMHF_INJECTED, extra=0) 防自抢占、双盘合并 AlreadyPassedThrough 零重零漏单测
```

### 8.2 Mission 6 三波次并行编码矩阵（同波次写集严格互斥 $W_i \cap W_j = \emptyset$）

*注：启动每波次前由 Mission 6 Lead 执行 `herdr-quota-check.sh --pretty`；当前 `3p` 处于红区（`< 15%`）时，编码 Worker 统一路由至 `Gemini 4 Neon (High / Medium)`，Wave 3 只读终审路由至 `Gemini 4 Carbon (Medium)`（若执行时 `3p` 恢复黄/绿区，Wave 3 可自动升格为 `Claude Opus 5.5 (Medium)`）。*

| 波次 | Worker Slug 与模型层级 | 严格互斥独占写集（`write_set`） | 单一可验证闭环职责与强制最小验证命令（带 `2>&1 \| tail -n 50`） |
| :--- | :--- | :--- | :--- |
| **Wave 1**<br>双端纯协议、微秒时钟校准、双鼠租约、双盘定序核与黄金向量单测<br>*（2 并行 Worker）* | **`w1-mac-core-arbiter`**<br>`L3-W` · `Gemini 4 Neon (High)` | `macos/Sources/Core/Peer/PeerClockSync.swift`,<br>`macos/Sources/Core/Peer/PeerProtocol.swift`,<br>`macos/Sources/Core/Synergy/SymmetricKvmArbitration.swift`,<br>`macos/Sources/Core/Synergy/SoftKvmStateMachine.swift`,<br>`macos/Sources/Core/Config.swift`,<br>`macos/Tests/SoftKvmTests.swift` | 实现 macOS 纯 Core `PeerClockSync`、`0x35` 25B 编解码、`0x32` v2 时标尾部编解码、`UnifiedEventPrecedence`（$\varepsilon$ 内 Mac 优先三元组）、`MotionLeaseArbiter`、`UnifiedKeyMergeQueue`、`PerSourceKeyTracker`、去主从对称 `SoftKvmStateMachine`（保留 `SoftKvmRole` 默认参数兼容桩使既有 `App` 与 `ZeroTccCalibrationWorkspaceTests` 不破）及 Golden Vectors 1~3 单测。<br>**验证**：`./test.sh 2>&1 \| tail -n 50` |
| **Wave 1** | **`w1-win-core-arbiter`**<br>`L3-W` · `Gemini 4 Neon (High)` | `windows/PeerProtocol.h`,<br>`windows/SoftKvmProtocol.h`,<br>`windows/InputServiceProtocol.h`,<br>`windows/tests/SoftKvmTests.cpp`,<br>`windows/tests/InputServiceTests.cpp` | 实现与 macOS `100%` 字节互通的纯 C++20 `PeerClockSync`、`0x35` 与 `0x32` v2 编解码、Mac-First 全序比较器、`MotionLeaseArbiter`、`UnifiedKeyMergeQueue`、`PerSourceKeyTracker`、对等 `SoftKvmStateMachine`、`ControllerHookPolicyEngine` 新策略位与 `isInjected` 过滤，以及 Golden Vectors 1~3 与 `InputService` 宿主机单测。<br>**验证**：`clang++ -std=c++20 -Wall -Wextra -Iwindows windows/tests/SoftKvmTests.cpp -o /tmp/win_soft_kvm_tests && /tmp/win_soft_kvm_tests && clang++ -std=c++20 -Wall -Wextra -Iwindows windows/tests/InputServiceTests.cpp -o /tmp/win_input_svc_tests && /tmp/win_input_svc_tests && clang++ -std=c++20 -Iwindows windows/tests/PeerTests.cpp -o /tmp/win_peer_tests && /tmp/win_peer_tests 2>&1 \| tail -n 50` |
| **Wave 2**<br>双端底层钩子引擎、`InputService` 高权协同、双向拖拽与极简对等 UI 集成<br>*（3 并行 Worker）* | **`w2-mac-app-integration`**<br>`L3-W` · `Gemini 4 Neon (High)` | `macos/Sources/Core/Peer/PeerConnection.swift`,<br>`macos/Sources/Core/Peer/PeerLinkDiagnostics.swift`,<br>`macos/Sources/App/SoftKvmController.swift`,<br>`macos/Sources/App/PeerLinkController.swift`,<br>`macos/Sources/App/ScreenCalibrationController.swift`,<br>`macos/Sources/App/PeerSettingsView.swift`,<br>`macos/Sources/App/MenuBarController.swift`,<br>`macos/Sources/App/AppState.swift` | 完成 `PeerConnection` `0x35` 原地微秒回包与采样调度、`SoftKvmController` 全对称 Tap、`Win` 鼠持锁期 `CGAssociate(0)` 吞本机鼠与 `injectedCursorPos` 无跳变重绑、`CGEvent.timestamp` 提取与 `UnifiedKeyMergeQueue` 驱动、L545 双向 `0x2B` 修复、权威回报率同步、校准去角色化及设置页/托盘/N2 对等 UI 改造，并校验通用签名 DR 不含 `cdhash`。<br>**验证**：`./test.sh && ./build.sh && codesign --verify --deep --strict build/MiDisplay.app && ! codesign -dr - build/MiDisplay.app 2>&1 \| grep -q cdhash 2>&1 \| tail -n 50` |
| **Wave 2** | **`w2-win-engine-service`**<br>`L3-W` · `Gemini 4 Neon (High)` | `windows/PeerLink.h`,<br>`windows/PeerLink.cpp`,<br>`windows/SoftKvmEngine.h`,<br>`windows/SoftKvmEngine.cpp`,<br>`windows/InputServiceClient.h`,<br>`windows/InputServiceClient.cpp`,<br>`windows/service/InputHelperRuntime.cpp` | 按第 7.1.2 节冻结 `SoftKvmEngine.h` 签名；完成 `PeerLink` `0x35` `ctrlReadThread` 微秒回包、移除 `SoftKvmEngine.cpp:346,2745,2930` `SetCursorPos` 无标回退、实现 `4×4` `CursorParkingShieldHwnd` 崩溃安全隐鼠、`MotionLease` 物理鼠吞噬（兼容 G HUB/雷蛇）、`UnifiedKeyMergeQueue` + `InputHelperRuntime` `kHookEventFlagAlreadyPassedThrough` 高权/UAC 零重零漏协同、L7527 双向 `0x2B` 修复。<br>**验证**：`clang++ -std=c++20 -Iwindows windows/tests/SoftKvmTests.cpp -o /tmp/win_soft_kvm_tests && /tmp/win_soft_kvm_tests && clang++ -std=c++20 -Iwindows windows/tests/InputServiceTests.cpp -o /tmp/win_input_svc_tests && /tmp/win_input_svc_tests && clang++ -std=c++20 -Iwindows windows/tests/ClipboardAndFileSyncTests.cpp -o /tmp/win_clip_tests && /tmp/win_clip_tests 2>&1 \| tail -n 50` |
| **Wave 2** | **`w2-win-ui-appstate`**<br>`L2-W` · `Gemini 4 Neon (Medium)` | `windows/Config.h`,<br>`windows/Config.cpp`,<br>`windows/TrayProtocol.h`,<br>`windows/AppState.h`,<br>`windows/AppState.cpp`,<br>`windows/SettingsWindow.h`,<br>`windows/SettingsWindow.cpp`,<br>`windows/ContextMenuWindow.cpp` | 按第 7.2 节扩展 `TrayProtocol.h`（`ToggleSoftKvmCursorLock` 置于 `Command::Exit` 之前，保持 POD `is_trivially_copyable_v`）；移除 `SettingsWindow.cpp` `[主控\|被控]` 分段行并常驻显示快捷键与切源焦点跟随；解除 `ContextMenuWindow.cpp:966` `kvmIsController` 门控并接入锁屏胶囊；完成 `AppState.cpp` 去角色化开关、切源跟随与校准驱动端判定。<br>**验证**：`clang++ -std=c++20 -Wall -Wextra -Iwindows -fsyntax-only windows/TrayProtocol.h && clang++ -std=c++20 -Iwindows windows/tests/PanelPlacementTests.cpp -o /tmp/win_panel_tests && /tmp/win_panel_tests && clang++ -std=c++20 -Iwindows windows/tests/PeerTests.cpp -o /tmp/win_peer_tests && /tmp/win_peer_tests 2>&1 \| tail -n 50` |
| **Wave 3**<br>只读异构架构与字节级协议终审<br>*（1 只读专家）* | **`w3-arch-review`**<br>`L4-W` · `--mode plan` (`no_worktree: true`)<br>红区 `Gemini 4 Carbon (Medium)` / 绿黄区 `Claude Opus 5.5 (Medium)` | 只读快照（`0` 文件修改） | 逐项终审：① 双端 `0x35`、`0x32 v2`、`0x30..0x34` 字节序与 JSON 键大小写 `100%` 一致；② `SoftKvmEngine.h` 与 `AppState.cpp` 调用签名完全闭合；③ `SetCursorPos` 无标注入分支已彻底清零且 `0x4D494453` 零回环成立；④ `Command::Exit` 枚举尾部不变量与 `Snapshot` POD 断言成立；⑤ `DESIGN.md` 零蓝色零 Emoji 与 macOS 稳定签名 DR 无 `cdhash` 成立。 |

### 8.3 无硬件确定性单元测试覆盖矩阵（CI & 本机 `100%` 必过）

Mission 6 在双端测试套件（`macos/Tests/SoftKvmTests.swift`、`windows/tests/SoftKvmTests.cpp`、`windows/tests/InputServiceTests.cpp`）中必须新增并通过以下确定性用例：

1. **黄金字节向量跨语言互解单测（Golden Vectors 1~3）**：
   - 验证 `0x35 KvmClockSync` 25B 帧、`0x32 KvmInputBatch v2` 60B 帧及 `0x34` 对称合体 JSON 在 Swift 与 C++20 编解码后逐字节相等；同时验证 `kBatchFlagHasTimingTrailer == 0` 时对 v1 `8 + 12N` 报文的 `100%` 兼容解码。
2. **`PeerClockSync` 16 样本最低 RTT 滤波与非对称抖动抗扰单测**：
   - 注入 16 组带随机正向排队尖峰（`+500 μs ~ +18,000 μs`）的合成乒乓样本，断言滤波器精确锁定最小 RTT 样本的 $\Delta\theta$，且 $\varepsilon = \text{clamp}(\text{minRtt}/2, 250, 4000)$ 在 `100 μs`、`1600 μs`、`20,000 μs` 三档 RTT 下分别输出 `250 μs`、`800 μs`、`4000 μs`。
3. **`Mac-First` 比较算子与三元组严格全序等价性穷举单测**：
   - 断言异构 `Mac ↔ Win` 下：当 $|t_{\text{Mac}} - t_{\text{Win}}| = 0$、`+\varepsilon`、`-\varepsilon` 时 **100% 判定 Mac 在前**；当 $t_{\text{Win}} = t_{\text{Mac}} - (\varepsilon + 1)$ 时 **严格判定 Win 在前**；同构 `Mac ↔ Mac` 与 `Win ↔ Win` 在 $\le \varepsilon$ 时按小写 `hostId` 字典序决胜；
   - 随机生成 `500` 组含双源交错微秒时标的事件序列，验证三元组排序 $\mathcal{K}(e)$ 严格保持各单源内部 `sourceSeq` 递增且满足反对称与传递律。
4. **`MotionLeaseArbiter` 乐观获锁、飞行 RTT 抢占、运动互斥与拖拽保锁单测**：
   - 静止态任一鼠移动即 `0 ms` 获锁；
   - 模拟 Win 鼠先在本地乐观获锁（$t_{\text{Win}} = 1000\,\mu\text{s}$），`2 ms` 后收到飞行中的 Mac 鼠起动包（$t_{\text{Mac}} = 1150\,\mu\text{s}, \varepsilon = 300\,\mu\text{s}$，落在 $\varepsilon$ 内），断言 **Mac 鼠成功无感抢占租约并触发 Win 乐观按键清理**；
   - 持锁鼠间隔 `100 ms < 150 ms` 持续移动时，另一只鼠的移动/点击/滚轮 `100%` 返回 `.swallowIgnore`；
   - 持锁鼠按住左键拖拽并静止停顿 `2000 ms > 150 ms`，断言因 `holderButtonsMask != 0` 租约**绝不到期**，另一只鼠仍被 `100%` 吞掉；松开左键并静默 `150 ms` 后另一只鼠首帧即刻无缝获锁。
5. **`UnifiedKeyMergeQueue` 与 `PerSourceKeyTracker` 双盘并发打字单测**：
   - 单盘间隔 `> 500 ms` 输入时断言 `0` 驻留直通；
   - 双盘在 `500 ms` 内同时敲击时，验证按 $\Delta_{\text{hold}}$ 与对立源水位超越正确定序输出（含同毫秒/误差窗内 Mac 字母排在 Win 字母之前）；
   - **跨盘修饰键并集断言**：模拟盘 A `Down(LeftShift)` → 盘 B `Down('a')` → 盘 A `Up(LeftShift)`（断言此时若盘 B 未按 Shift 则释放 Shift；反之若盘 A 和盘 B 同时按住 `LeftShift`，盘 A 先松开时 **绝不发出 OS `Shift Up`**，直至盘 B 也松开时才发出唯一一次 `Shift Up`）。
6. **对称合体状态机、LWW 同按决胜、同跨 Glare 消解与四象限 `0x2B` 路由单测**：
   - 验证在 Mac 或 Win 任意一端按 Toggle ON，发起端进入 `PooledLocalFocus`、对端收到 `0x34` 直接一步进入 `PooledRemoteFocus`；
   - 验证双端同毫秒按 Toggle ON 或同毫秒互发 `0x30 KvmCrossEnter` 时，双端状态严格收敛至唯一 `activeFocusHostId`（Mac 优先），绝不出现双端同时 `PooledRemoteFocus`（双隐光标死锁）；
   - 验证 `2 × 2` 四象限拖拽（Mac/Win 鼠 × Mac→Win / Win→Mac）下 `0x2B(enter)` 的正向/反向路由谓词 `100%` 零误判。
7. **`MiDisplayInputService` 高权/UAC 协同单测（`InputServiceTests.cpp`）**：
   - 验证 `kPolicyFlagSwallowLocalMouseForPeerLease` 激活时放行 `0x4D494453ULL` 并吞掉物理鼠与第三方注入鼠；
   - 验证 `RawMouseInput::isInjected = true, extraInfo = 0`（模拟残留 `SetCursorPos`）不会误触发物理状态跳变；
   - 验证 `kPolicyFlagSwallowLocalKeysForMerge` 在 `0 <-> 1` 切换前后，`kHookEventFlagAlreadyPassedThrough` 严格保证高权桌面按键 `0` 重复、`0` 漏吞。

### 8.4 双机真机终局验收清单（Definition of Done）

- [ ] **去主从对称 UI 与单色规范验收**：macOS 与 Windows「多机协同」设置页已彻底无「设备角色（主控/被控）」行；双端均常驻展示「穿越快捷键」「切源自动跟随焦点」与托盘右键「开启/关闭跨屏 + 锁定当前屏/解锁跨屏边」双胶囊；界面与 N2 弹窗无任何 `#0071E3`/`#007AFF` 蓝色、无 Emoji、无「主控端/被控端」残留字样。
- [ ] **任意端一键合体与全场唯一光标验收**：在 `Locked` 态下按 Mac `⌃+⌘+K`，唯一光标留在 Mac 原地、Windows 光标立即隐藏消失，此时直接晃动 Windows 物理鼠标即可驱动 Mac 屏上的这颗光标；按 Toggle OFF 双端恢复两颗独立光标；再按 Windows `Ctrl+Alt+K`，唯一光标留在 Windows 原地、Mac 光标立即隐藏消失，直接晃动 Mac 物理鼠标/触控板即可驱动 Windows 屏上的这颗光标；合体期间双端托盘 `↔` 同步 `700 ms` 闪烁。
- [ ] **双鼠先动互斥与无跳变接棒真机验收**：当共享光标在 Mac 屏（或 Windows 屏，含管理员窗口与 UAC 弹窗）上时，先持续移动鼠标 A，期间剧烈晃动/点击/滚轮鼠标 B，屏幕光标丝毫不抖动、不误点（`100%` 吞掉 B）；按住鼠标 A 左键框选/拖拽并停手不动 `3 秒`，晃动鼠标 B 仍被 `100%` 忽略；松开鼠标 A 停手 `0.2 秒` 后移动鼠标 B，光标从当前精确像素 `0 px` 跳变丝滑接棒，全程零乒乓回环（罗技 G HUB / 雷蛇侧键正常可用）。
- [ ] **双盘同敲硬件时间戳定序与跨盘修饰键真机验收**：打开文本编辑器，单人用一把键盘盲打体感 `0` 延迟；两人同时在 Mac 键盘与 Windows 键盘高速敲击（含 Windows 管理员终端与 UAC 密码框），字符输出无漏字、无重字（`0` 双影字符）；一把键盘按住 `Shift` 另一把键盘敲字母稳定输出大写，松开或跨屏推过接缝无任何粘滞长按键。
- [ ] **四象限双向文件拖拽、锁屏与 `3×Esc` 验收**：分别使用 Mac 鼠标与 Windows 鼠标测试 `Mac → Win` 与 `Win → Mac` 文件拖拽全部 4 种组合均顺畅落盘；开启「锁定当前屏」后光标推至屏幕边缘不再跨屏但双端键鼠仍可共同操控；任意一端物理键盘连按 `3×Esc` 双端立即释放所有按键并退回各自独立光标 `Locked` 态。
- [ ] **签名与免重授覆盖升级验收**：macOS `codesign --verify --deep --strict build/MiDisplay.app` 通过且 `codesign -dr - build/MiDisplay.app` 不含 `cdhash`。
