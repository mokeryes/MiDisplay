# 跨设备三栏折叠音频混合器架构与产品规格书（`AUDIO_MIXER_SPEC`）

- **文档状态**：已拍板立项规格书（Mission 5 多 Wave 并行编码唯一权威输入）
- **目标版本**：MiDisplay Dual-Platform Audio Synergy（macOS 13.0+ & Windows 10 2004+ / 11）
- **定稿交互原型**：`tray-audio-v2-slide-aside.html`（三栏水平手风琴 + 零滑轨液态水位瓷片 + 麦克风选中滑动让位露出双列电脑网格）
- **设计语言基线**：根目录 [`DESIGN.md`](../DESIGN.md)（iOS 26 Liquid Glass 单色极简体系）与 [`AGENTS.md`](../AGENTS.md)

> [!IMPORTANT]
> **四大工程红线（Mission 5 全员 Worker 强制遵守）**
> 1. **$0 零付费签名与零内核驱动底线**：严禁引入需付费 Apple Developer ID Kext / SystemExtension 权限或 Windows EV 内核签名的自研驱动；macOS 构建须保持 [`build.sh`](../build.sh) 分层稳定代码签名（锚定 `subject.OU` 的 Designated Requirement，不含 `cdhash`，确保「设备控制和数据访问」「系统音频录制」「麦克风」三项 TCC 授权跨版本覆盖升级免重授）。
> 2. **无 Xcode 纯 `swiftc` 跨版本直编**：macOS 维持 `-target arm64-apple-macos13.0` 与 `x86_64-apple-macos13.0` 通用二进制直编；一切 macOS 14.2+（如 `AudioHardwareCreateProcessTap`）或 macOS 26.0+（如 `.glassEffect`）API 必须包裹 `#available` 守卫，且纯逻辑与协议层必须落入 `macos/Sources/Core/` 以通过 [`test.sh`](../test.sh) 独立编译单测。
> 3. **Windows 双进程低内存守护架构**：Windows 维持单二进制双进程模型——所有音频采集、UDP 媒体收发、ASRC/AEC3 DSP、WASAPI 定向渲染与 `PeerLink` 状态同步**必须运行在 `< 15 MiB` 的常驻托盘守护进程（`MiDisplay.exe`）**，仅通过 [`windows/TrayProtocol.h`](../windows/TrayProtocol.h) 的平凡可拷贝（`trivially_copyable` POD）快照与 `WM_COPYDATA` 驱动常驻隐藏子进程（`MiDisplay.exe --ui <pid>`）。
> 4. **Liquid Glass 单色视觉铁律**：严格遵循 [`DESIGN.md`](../DESIGN.md) 双层分离（内容卡片层绝不玻璃化，仅顶栏浮动按钮与 HUD 使用玻璃层）；全局禁用 `#0071E3` / `#007AFF` 蓝色与 Emoji，`Jade`（`#1A9E6F` / `#2CC28B`）像素占比 `≤ 2%` 且仅用于唯一激活收音态/在线信号点，浅色与深色模式正文及数值对比度 `≥ 4.5:1`。

---

## 1. 产品愿景、现有代码基线与旧版音量架构收编

### 1.1 核心业务目标与全网混音拓扑

在多台电脑（如办公桌上的 `MacBook Pro` + `Windows 台式机`，或 `2~4` 台混合主机）协同工作时，用户痛点集中在三件事：**耳机不能同时听两台电脑的声音**、**一套麦克风不能免插拔给多台电脑开会/语音且随时防串麦**、**不同电脑与外接显示器/音响/AirPods 的音量控制割裂且摘下耳机易意外外放社死**。

MiDisplay 跨设备音频混合器将全网已配对主机的**音频输入（麦克风）**、**电脑系统音源**与**物理发声设备**抽象为一张实时分布式声学路由矩阵，浓缩进托盘主面板的**三栏水平折叠卡片（3-Column Accordion Deck）**：

```mermaid
flowchart LR
    subgraph Col1["第 1 栏：麦克风（全局单选互斥 -> 多机分发）"]
        M1["MacBook 内置麦"]
        M2["AirPods 麦克风"]
        M3["Windows 外置 USB 麦"]
    end

    subgraph AEC["智能回声消除（按需自动介入）"]
        AEC3["WebRTC AEC3 自适应滤波（仅第 3 栏含外放时启用）"]
    end

    subgraph Receivers["麦克风接收电脑网格（2 列多选）"]
        R_Mac["MacBook 接收收音"]
        R_Win["Windows 接收收音（虚拟麦 VB-Cable / BlackHole）"]
    end

    subgraph Col2["第 2 栏：电脑音源（0-100% 独立比例）"]
        H_Mac["MacBook 音源 Vol(H_mac) · CoreAudio ProcessTap"]
        H_Win["Windows 音源 Vol(H_win) · WASAPI ProcessLoopback"]
    end

    subgraph Matrix["乘法级联混音矩阵 + Soft Limiter"]
        BUS["EffectiveGain(H_i -> O_j) = Vol(H_i)/100 × Vol(O_j)/100"]
    end

    subgraph Col3["第 3 栏：发声设备（多选并发渲染 + 防社死保护）"]
        O1["AirPods Pro (Mac AUHAL)"]
        O2["Redmi 27U (BLE/ADB 或 DDC 0x62)"]
        O3["桌面 USB DAC 音响 (Win WASAPI)"]
    end

    M1 & M2 & M3 -->|"同一时刻仅 1 只激活"| AEC3
    AEC3 --> R_Mac & R_Win
    H_Mac & H_Win -->|"5ms UDP PCM / PI-ASRC"| BUS
    BUS --> O1 & O2 & O3
    BUS -.->|"非耳机外放混音参考流 Render Ref"| AEC3
```

### 1.2 双端现有代码基线精确核对

规格书中所有模块落点、窗口宽度、IPC 消息与协议号均严格对齐现网源码：

| 架构维度 | macOS 现网基线 | Windows 现网基线 | 混合器架构衔接约束 |
| :--- | :--- | :--- | :--- |
| **托盘面板容器与净宽** | [`macos/Sources/App/PanelContent.swift`](../macos/Sources/App/PanelContent.swift)：`popupWidth = 376` pt（独立窗口初值 `380 × 610`），左右内边距 `16` pt → **卡片可用净宽 `344` pt** | [`windows/MainWindow.cpp`](../windows/MainWindow.cpp)：`kPanelWidthDip = 376.0` DIP，左右内边距 `16.0` DIP → **卡片可用净宽 `344.0` DIP** | 三栏卡片在双端共享完全一致的 `344` pt/DIP 外宽预算；支持右键模块菜单显隐 |
| **面板动态测高机制** | [`MenuBarController.swift`](../macos/Sources/App/MenuBarController.swift) 使用 `.fixedSize(horizontal: false, vertical: true)` + `PanelContentHeightKey` 离屏测高 | `MainWindow::ResizeToFitContent()` 调用 `m_contentStack.Measure({ 376.0f, ∞ })` 动态计算窗口高度 | **严禁在 `PanelContent` 内使用 `LazyVStack` / `LazyVGrid`**；音频卡采用确定性高度 `338` pt（内部三栏舱高 `312` pt） |
| **进程与状态所有权** | 单进程：`@MainActor class AppState` 持有 `PeerLinkController`、`SystemAudioOutputMonitor`、`VolumeKeyInterceptor` 及显示器控制器 | 双进程：托盘守护进程持有 `AppState`、`PeerLink::Manager`、`AudioAwareVolumeKeys`；`--ui` 子进程仅渲染 XAML 与 Direct2D HUD | Windows 音频引擎必须驻留托盘守护进程，`TrayProtocol::Snapshot` 维持 `is_trivially_copyable_v` |
| **音量键拦截与加速** | [`VolumeKeyInterceptor.swift`](../macos/Sources/App/VolumeKeyInterceptor.swift)（`CGEvent.tapCreate` `nxSysDefinedType=14`）+ [`VolumeKeyPolicy.swift`](../macos/Sources/Core/VolumeKeyPolicy.swift)（`⌥ Option` 透传原生音量）+ [`VolumeAccelerator.swift`](../macos/Sources/Core/VolumeAccelerator.swift) | [`TrayHost.cpp`](../windows/TrayHost.cpp) `AudioAwareVolumeKeys`（`WH_KEYBOARD_LL` `VK_VOLUME_*`）+ [`VolumeKeyPolicy.h`](../windows/VolumeKeyPolicy.h)（修饰键透传） | 保留无修饰键全局拦截与 `VolumeStepAccelerator` 90ms 节流阶梯，改由混合器统一路由至第 3 栏当前开启的发声设备 |
| **音量 HUD 浮层** | [`VolumeHUD.swift`](../macos/Sources/App/VolumeHUD.swift)：`FloatingHudSurface` 胶囊 `288 × 68` pt（含阴影面板 `324 × 104`），`1.15s` 自动淡出 | [`VolumeHud.cpp`](../windows/VolumeHud.cpp)：Direct2D + `UpdateLayeredWindow` 分层透明胶囊 `288 × 68` DIP，`1.20s` 自动淡出 | 直接复用现有双端 Liquid Glass `VolumeHUD`，扩展标题显示激活发声设备名或 `"混合输出 · K 路"` |
| **显示器硬件音频驱动** | Tier 1 Redmi BLE（`VOLUME <0..100> [1]\n` / `MUTE [1]\n`）+ 无线 ADB（`VolDirectTool.jar` `STREAM_MUSIC=3`）+ [`VolumeSyncQueue.swift`](../macos/Sources/Core/VolumeSyncQueue.swift)；Tier 2 DDC/CI `VCP 0x62` / `0x8D`（[`DdcDriverMac.swift`](../macos/Sources/Core/Ddc/DdcDriverMac.swift) + [`DdcAudioMuteState`](../macos/Sources/Core/Ddc/DdcProtocol.swift)） | Tier 1 Redmi BLE（[`BleProtocol.h`](../windows/BleProtocol.h)）+ ADB（[`Device.cpp`](../windows/Device.cpp) `VolDirect`）+ [`VolumeSyncQueue.cpp`](../windows/VolumeSyncQueue.cpp)；Tier 2 `dxva2.dll` DDC/CI `0x62` / `0x8D`（[`DdcMonitor.cpp`](../windows/DdcMonitor.cpp) + `DdcProtocol::AudioMuteState`） | 下沉封装为第 3 栏显示器类型发声设备的**硬件音量执行后端**，不支持 `VCP 0x62` 的外接屏自动回退软件数字增益 |
| **跨机网络协议与主机 ID** | [`PeerProtocol.swift`](../macos/Sources/Core/Peer/PeerProtocol.swift) & [`PeerConnection.swift`](../macos/Sources/Core/Peer/PeerConnection.swift)：UDP `49527`（`MDP1`），TCP Control `49528` / Bulk `49529`（`MDH2` 握手后 12B 大端明文帧头），已用 `0x01..0x34`；主机标识为 `PeerIdentityStore.hostId`（36 字符小写 UUID） | [`PeerProtocol.h`](../windows/PeerProtocol.h) & [`PeerLink.cpp`](../windows/PeerLink.cpp)：完全对称的 `49527/49528/49529` 与 12B `FrameHeader`，已用 `0x01..0x34`；主机标识为 `PeerLinkConfig::localHostId`（36 字符小写 UUID） | 控制面复用 TCP `49528` 分配 **`0x40–0x46`**（与 BLE 租约 8 位大写十六进制 `Config.hostId` 严格区分）；媒体面新建独立双栈 UDP 端口（默认 **`49530`**） |

### 1.3 旧版音量控制收编与设置项退役方案

混合器上线后，完全收编并升级原有的单屏/默认输出音量路由逻辑，消除「系统音量、显示器音量、跨机音量三套规则打架」的心智负担：

| 旧版配置 / UI 元素 | macOS 源码位置与持久化键 | Windows 源码位置与注册表键 | 收编与迁移处置方式 |
| :--- | :--- | :--- | :--- |
| **「智能音频输出路由」**<br>（跟随当前输出设备 / 始终控制光标所在屏） | `SettingsView.swift` 通用页 + `AppState.audioVolumeRoutingMode`（`MiDisplay.audioVolumeRoutingMode.v1`） | `SettingsWindow.cpp:5390` `m_audioRoutingSegment` + `Config::GetAudioVolumeRoutingMode`（`HKCU\...\AudioVolumeRoutingMode`） | **正式退役 UI 与分支逻辑**：键盘音量键语义统一升级为「调节混合器第 3 栏当前开启的发声设备音量」。保留旧键静默忽略，无需清理用户历史 plist/注册表 |
| **「音量键控制目标」**<br>（光标所在屏 / 面板选中屏 / 指定屏） | `SettingsView.swift` + `Config.volumeKeyTargetKey`（`MonitorSwitch.volumeKeyTarget`） | `SettingsWindow.cpp:5428` `m_mediaTargetSegment` 中 `HotkeysJson.volumeTarget` | **拆解收编**：**亮度键**继续保留「亮度控制目标」（跟随光标屏幕/选中屏幕/全部同步）；**音量键**不再按光标位置猜屏幕，统一绑定第 3 栏激活发声设备集合 |
| **外接显示器详情页「接管键盘音量键」逐屏开关** | `ExternalDisplaySettingsDetailView.swift` `DdcDisplaySettings.captureVolumeKeys` | `SettingsWindow.cpp:3864` `m_extCaptureVolumeToggle`（`ExternalDisplaysJson[].captureVolumeKeys`） | **正式退役逐屏开关**：仅保留通用页全局「接管键盘音量键」（默认开启）；某台显示器是否响应全局音量键完全取决于它是否在第 3 栏被点亮开启 |
| **面板单显示器卡片内的旧「音量」滑轨块** | `PanelContent.swift` 中 `MonitorPanelBody`（背光与音量卡下半区）及 `ExternalDisplayPanelBody.volumeBlock` | `MainWindow.cpp` `BuildSlidersCard()` 中的 `m_volumeBlock` | **收编合一**：当「音频混合器卡片」在主面板显示时，显示器卡片仅保留纯粹的显示控制（输入源、亮度、对比度、画质/分区背光），显示器扬声器统一作为第 3 栏发声设备瓷片调控，杜绝同一面板出现两条音量条 |

---

## 2. 托盘三栏水平折叠交互规格（3-Column Accordion Deck）

### 2.1 容器几何预算、同心圆角与折叠宽度数学

音频混合器作为一张一级 `AirCard` 置于托盘主控面板（`PanelContent.swift` / `MainWindow.cpp`）中，位于显示器亮度控制卡下方、显示电源/拓扑卡上方，并在托盘图标右键模块开关（`MenuBarPanelVisibility` / `ContextMenuWindow`）中新增 `showAudioMixerInPanel`（默认 `true`）。

在双端统一的 **`376` pt/DIP** 托盘弹窗与 **`16` pt/DIP** 左右边距下，卡片与三栏几何参数精确如下：

| 层级与组件 | 尺寸 / 半径公式 | 精确数值（pt / DIP） | 设计依据与布局不变量 |
| :--- | :--- | :--- | :--- |
| **混合器外层卡片（`AudioMixerDeckCard`）** | 外宽 `376 - 16×2`，连续圆角 `R_card`，内边距 `P_card` | 宽 **`344`**，圆角 **`24`**（`.continuous`），内边距 **`10`** | 舱内可用净宽 `344 - 10×2 = 324` pt/DIP |
| **三栏水平轨道（`DeckColumnsRow`）** | 固定高度 `H_deck`，栏间距 `G_col = 7` | 宽 **`324`**，高 **`312`**，间距 **`7` × 2 = `14`** | 三栏净宽总和恒为 `324 - 14 = 310` pt/DIP；固定高度保证离屏测高 `0` 抖动 |
| **闭合态分栏（`Collapsed Pillar`）** | 固定宽度 `W_col_closed`，同心圆角 `24 - 10 = 14`（取视觉平衡 **`16`**） | 宽 **`56`**（占内舱 `17.3%`，位于 `1/5 ~ 1/4` 区间），内边距 `10 × 4` | 仅占一个 `26×26` 栏顶图标加安全呼吸边的极窄柱体 |
| **展开态主栏（`Expanded Stage`）** | 单栏展开：`310 - 56×2` | 宽 **`198`**，内边距 `10（顶） / 9（左右） / 9（底）` | 展开栏内部列表净宽 `198 - 9×2 = 180` pt/DIP |
| **全闭合三等分态（`All-Closed Summary`）** | 当用户再次点击当前展开栏顶将其闭合（`expandedCol == nil`）：`310 / 3` | 每栏均宽 **`103.3`** | 三栏并列展示状态点、竖向液态水位柱与摘要数值 |
| **麦克风下层 2 列电脑网格（`Hosts2ColGrid`）** | 展开栏净宽 `180`，列间距 `6`，每行固定 2 台电脑 | 单台电脑格宽 **`(180 - 6) / 2 = 87`**，圆角 **`11`**，内边距 `8` | 使用静态两列行组（`VStack` + 成对 `HStack` / WinUI `Grid`），**严禁 `LazyVGrid`** |
| **通用液态水位瓷片（`LiquidScrubTile`）** | 展开栏全宽 `180`，圆角 **`12`**，内边距 `8 × 10` | 宽 **`180`**，单行双层文本高 **`44~48`** | 取消一切传统圆球滑块，整张瓷片即为触控/鼠标手势面 |
| **底部极简手势提示条（`DeckFooterHint`）** | 卡片底部 `1` 行双端对齐辅助文案 | 高 **`14`**，字号 **`10.5`**（`Titanium`） | 左：`点栏顶图标展开/折叠`；右：`单击静音 · 按住横拖调音量` |

**折叠过渡动画参数**：
- **macOS（SwiftUI）**：`reduceMotion ? nil : .spring(response: 0.36, dampingFraction: 0.84, blendDuration: 0.1)`；展开栏号持久化于 `@AppStorage("MiDisplay.audioMixer.expandedCol")`（默认 `"mic"` 或上次停留栏）。
- **Windows（WinUI 3 C++/WinRT）**：读取 `UISettings().AnimationsEnabled()`；开启时以 `Composition` / `DispatcherQueueTimer`（`120 Hz` 帧步进，`380 ms` `cubic-bezier(0.22, 1.0, 0.36, 1.0)` 缓动函数）平滑插值三栏 `ColumnDefinition::Width`，展开栏号持久化于 `HKCU\Software\Wuhan\MiDisplay\AudioExpandedColumn`。

### 2.2 视觉令牌与单色对比度规范（Light / Dark）

严格遵循 [`DESIGN.md`](../DESIGN.md) 与现有 `DesignSystem.swift` / `UiTheme.h` 令牌，不引入任何蓝色或装饰性渐变：

| 语义角色 | 浅色模式（Light） | 深色模式（Dark） | 用途与无障碍对比度约束 |
| :--- | :--- | :--- | :--- |
| **外卡底面 `surface`** | `#FFFFFF` @ `0.92` | `#1F1F24` @ `0.92` | 一级内容卡底色，带 `0.5 pt` 顶亮边缘高光 `rim`（**非玻璃材质**） |
| **展开栏舞台底面 `surfaceSolid`** | `#FFFFFF`（实色，`1.0`） | `#232329`（实色，`1.0`） | 当前展开栏抬升面，配 `hairStrong` 描边区分于闭合栏 |
| **闭合栏 / 瓷片静息底面 `tile`** | `#F2F2F5`（悬停 `#EAEAEF`） | `#2A2A32`（悬停 `#33333D`） | 闭合柱、未激活瓷片、抽屉把手底色 |
| **液态水位填充层 `scrubFillActive`** | `rgba(17, 17, 20, 0.13)` | `rgba(242, 242, 245, 0.16)` | 瓷片内部从左向右生长的液态音量水位层；静音态降至 `0.04` 透明度 |
| **主墨色 `ink` / 反白字 `inkInv`** | `#111114` / `#FFFFFF` | `#F2F2F5` / `#111114` | 设备名、百分比数值（强制 `.monospacedDigit()` / `tnum`）、展开态栏顶 `26×26` 反色 Logo 块、已开启接收收音的电脑网格底色（对比度 `> 13:1`） |
| **次级钛灰 `titanium`** | `#56565E` | `#A0A0AA` | 归属主机副标题、底部手势说明、闭合态摘要字（相对 `tile`/`surface` 对比度 `≥ 4.8:1`） |
| **唯一收音信号绿 `jade`** | `#1A9E6F`（文字 `#117A55`） | `#2CC48D` | **仅用于**当前唯一收音麦克风的 `6×6` 状态圆点与闭合态接收电脑圆点（面积 `< 0.5%`） |
| **静音/闭麦警示色 `ember`** | `#D9480F`（文字 `#B53808`） | `#F06A38` | **仅用于**闭麦状态点及瓷片静音时的右侧 `"闭麦"` / `"静音"` 标签（对比度 `≥ 4.6:1`） |

**闭合态（`56` pt/DIP 窄柱）统一内部布局**（从上至下垂直居中排列）：
1. **顶部栏图标井（`26 × 26` pt，圆角 `8` pt）**：左栏为麦克风矢量图标（闭麦时切换斜杠闭麦图标）、中栏为显示器/电脑矢量图标、右栏为扬声器声波矢量图标。
2. **微型状态点阵列（纵向 `4` pt 间距，`6 × 6` pt 圆点）**：
   - 麦克风栏：每个在线主机 1 颗点，正在接收收音且未闭麦的主机亮 `jade`，其余为 `hairStrong`；
   - 电脑音源栏：每台在线电脑 1 颗点，未静音的音源亮 `ink`；
   - 发声设备栏：每个输出设备（最多展示前 6 颗）1 颗点，正在发声的设备亮 `ink`。
3. **竖向液态水位微条（宽 `8` pt，最大高 `120` pt，胶囊圆角）**：底部向上填充 `ink`（静音时变淡为 `titanium2 @ 0.45`）：
   - 麦克风栏填充高度 = 当前主麦音量（闭麦为 `0%`）；
   - 电脑音源栏填充高度 = 当前开启音源的平均音量；
   - 发声设备栏填充高度 = 当前开启发声设备的平均音量。
4. **底部等宽数字摘要（`10.5` pt Semibold）**：麦克风栏显示 `"75%"` 或 `"闭麦"`；电脑音源栏显示 `"2/2"`（开启数/在线总数）；发声设备栏显示 `"1 路"`（当前激活发声设备数）。

### 2.3 三栏详细交互与首栏「滑动让位揭幕双列电脑」状态机

#### 首栏（左）：麦克风栏（单选互斥 + 方案 1 进阶揭幕动效）

- **全局单选互斥铁律**：聚合全网所有在线主机上报的可用音频输入设备（如 `MacBook 内置麦`、`AirPods Pro 麦克风`、`Windows 阵列麦`、`外置 USB 电容麦`）。**同一时刻全网仅允许唯一 1 只麦克风处于激活收音态（`activeMicId`）**，从根源消灭多麦同开导致的房间相位干涉与双重回声。
- **同空间上下双层揭幕舞台（`MicExpandedShell`）**：
  为在不拓宽 `376` pt 托盘面板的前提下优雅完成「选定唯一麦克风」与「指定哪几台电脑获取该麦克风收音」两步操作，展开后的麦克风栏采用**持久化双层舞台节点**（严禁切换状态时销毁重建节点导致动画断裂）：
  1. **栏顶栏头（`ColHead`）**：左侧反色麦克风图标 + `"麦克风"` 标题（点击栏头空白处折叠本栏）；右侧胶囊按钮在揭幕态显示 **`"换麦"`**，在选麦列表态高亮显示 **`"返回"`**。
  2. **顶部停驻主麦槽（`MicPinnedSlot`）**：
     - 在揭幕态（`micRevealed == true`）平滑展开至 `maxHeight: 62` pt（`marginBottom: 8` pt），承载当前唯一选中的麦克风液态水位瓷片（`1 pt` `ink` 实线高亮边框 + `jade`/`ember` 状态点 + `"<归属主机> · 唯一收音中"` / `"已闭麦"` 副标题）；
     - 支持**单击切换全局闭麦/开麦**、**按住横向拖动调节麦克风采集增益 `0–100%`**；
     - 在选麦列表态（`micRevealed == false`）平滑收起至 `maxHeight: 0, opacity: 0`。
  3. **下部双层重叠舞台（`MicStage`，`overflow: hidden`，圆角 `12` pt）**：
     - **底层：接收电脑双列网格（`HiddenHostsLayer`）**：顶部带 `"收音送往电脑（可多选）"` 与 `"M/N"` 计数说明；下方为**每行固定 2 台电脑（2-column grid，单格宽 `87` pt）**的网格。单击任意电脑格即可独立切换该电脑是否接收当前主麦收音（开启态整格填充反色 `ink` + 麦克风小图标 + `"接收收音"`；关闭态为 `tile` 底色 + 闭麦小图标 + `"未接收"`）。支持多台电脑同时获取收音（如 Mac 会议 + Win 游戏语音同开），也支持随时单点关闭某台电脑防止串麦。
     - **上层：其余麦克风滑动帘（`OtherMicsCurtain`）**：
       - **选麦态（`micRevealed == false`）**：`transform: translateY(0)` 完全覆盖下部舞台，列出全网所有可用麦克风瓷片（当前选中项带 `jade` 点与当前百分比，其余项右侧显示 `"选择"`）。
       - **选中让位态（`micRevealed == true`，默认动效为向下滑落让位）**：用户点击任意麦克风后，被选麦克风升入顶部 `MicPinnedSlot`（若原音量为 `0%` 自动恢复至 `70%` 并解除闭麦），其余未选中的 $N-1$ 只麦克风作为整体帘幕沿 `cubic-bezier(0.22, 1, 0.36, 1)`（`420 ms`）平滑向下滑落至 **`translateY(calc(100% - 30pt))`**，在舞台最底边保留一条 `30` pt 高的收拢抽屉把手 **`"其他 K 个麦克风 ▴"`**（当全网仅有 `1` 只麦克风时，把手显示 `"当前仅 1 个可用麦克风"` 且不遮挡网格，底层 `HiddenHostsLayer` 底部留出 `36` pt `padding-bottom` 确保最后一行电脑永不被把手遮挡）；同时底层双列电脑网格从 `scale(0.95), opacity: 0` 揭幕浮现至 `scale(1.0), opacity: 1`。
       - **随时呼回重选**：点击底边 `"其他 K 个麦克风 ▴"` 把手或栏顶 `"换麦"` 胶囊，滑动帘即刻逆向滑回 `translateY(0)` 供切换另一只麦克风。

```mermaid
stateDiagram-v2
    [*] --> MicRevealed: 面板打开（默认已选定上次/本机首选麦克风）

    state "揭幕收音态 (micRevealed = true)" as MicRevealed {
        [*] --> ActivePinned
        ActivePinned: 顶部停驻唯一主麦瓷片（单击闭麦 / 横拖 0-100%）
        ActivePinned: 其余麦克风滑落至底边 30pt 把手「其他 K 个麦克风 ▴」
        ActivePinned: 下层揭幕露出 2 列接收电脑网格（单击任意电脑独立开关收音）
    }

    state "全量选麦态 (micRevealed = false)" as MicPicker {
        [*] --> FullCurtain
        FullCurtain: 顶部停驻槽收起，滑动帘滑回 translateY(0)
        FullCurtain: 展示全网所有麦克风列表供单选切换
    }

    MicRevealed --> MicPicker: 点击底边「其他 K 个麦克风 ▴」把手 或 栏顶「换麦」
    MicPicker --> MicRevealed: 点击任意麦克风（切换唯一主麦并滑动让位）
    MicPicker --> MicRevealed: 点击栏顶「返回」胶囊（保持原主麦不变）
```

#### 第二栏（中）：电脑音源栏（多音源独立比例与一键全开/全关）

- **栏头**：左侧反色电脑图标 + `"电脑音源"` 标题；右侧快捷胶囊按钮：当所有在线电脑均处于开启（未静音）态时显示 **`"全关"`**，否则显示 **`"全开"`**（点击一键批量静音或恢复全网所有电脑音源）。
- **音源列表**：无论当前在线聚合了多少台设备（单机 1 台、双机 2 台或未来多机 $N$ 台），每台设备固定渲染为 **1 张液态水位瓷片**：
  - 主标题：主机名称（如 `MacBook Pro`、`Windows PC`）；
  - 副标题：开启态显示系统标识（`macOS` / `Win 11`，若本机处于零延迟直通态显示 `本机直出`），静音态显示 `"音源已静音"`；
  - 右侧读数：开启态显示 `0%–100%`（等宽数字），静音态显示 `ember` 色 `"静音"`；
  - 手势：单击静音/恢复该台电脑音源；按住横拖实时调节该电脑音源混音音量比例 `0–100%`。

#### 第三栏（右）：发声设备栏（跨机多选并发出声）

- **栏头**：左侧反色扬声器图标 + `"发声设备"` 标题；右侧静默状态胶囊显示 **`"多选 · K"`**（$K$ 为当前同时点亮发声的设备数量）。
- **设备聚合与排序规则**：聚合全网各台电脑上的所有可用音频输出端点（内置扬声器、3.5mm 有线耳机、USB DAC / 桌面音响、AirPods / 蓝牙耳机、HDMI/DP/雷电外接显示器及 Redmi G Pro 27U 智能屏）。排序优先级为：**当前开启（未静音）设备置顶 → 本机物理设备 → 对端主机设备**（同组内按最近使用时间与名称稳定排序，拖动调音期间绝不重排跳动）。
- **瓷片展示与手势**：
  - 左侧可选微型设备类别线性图标（耳机类显示 AirPods/耳机线标、显示器类显示屏幕线标）+ 设备名称（如 `AirPods Pro`、`Redmi 27U`、`桌面音响`）+ 副标题归属主机名（如 `MacBook`、`Windows`；若耳机离线挂起则显示 `"已断连挂起"`）；
  - **支持多选同时开启多个发声设备**（例如两副耳机一起看电影，或桌面音响 + 显示器音响同时发声）；每一项通过单击切换开启/静音，按住横拖独立调节该发声设备的输出上限音量 `0–100%`。

### 2.4 统一零滑轨液态水位手势状态机（`LiquidScrubGesture`）

三栏内所有可调音瓷片（顶部停驻主麦瓷片、各电脑音源瓷片、各发声设备瓷片）共享同一套无滑块指针手势状态机：

1. **按下捕获（`PointerDown` / 左键按下）**：记录起始屏幕横坐标 $x_0$、瓷片宽度 $W_{\text{tile}}$、当前音量 $V_0 \in [0, 100]$，锁定指针捕获（Web/WinUI `CapturePointer`，macOS SwiftUI `DragGesture(minimumDistance: 0)`），设置 `isDragging = false`。
2. **水平位移判定（`PointerMove`）**：计算 $\Delta x = x - x_0$：
   - 若 $|\Delta x| < 5\text{ pt/DIP}$ 且 `isDragging == false`：保持静息，不修改音量（过滤手部微颤）；
   - 一旦 $|\Delta x| \ge 5\text{ pt/DIP}$：锁入 **`isDragging = true`**（瓷片呈现 `ink` 细描边与 `0.992` 微缩放触感反馈），按 `85%` 有效行程映射增量（留出两端容差，无需从最左边缘拖到最右边缘即可拉满 `100%`）：
     $$S = \max(100,\; 0.85 \times W_{\text{tile}}), \qquad V_{\text{next}} = \text{clamp}\!\left(0,\; 100,\; \text{round}\!\left(V_0 + \frac{\Delta x}{S} \times 100\right)\right)$$
   - 实时更新本地水位宽度为 $V_{\text{next}}\%$（`0 ms` 视觉延迟），当 $V_{\text{next}} == 0$ 时自动置 `muted = true`，当 $V_{\text{next}} > 0$ 时自动解除 `muted = false`；向底层硬件/网络层以 **`50 ms` 最新值合并节流（Trailing Coalesce）** 下发预览增益。
3. **抬起提交（`PointerUp` / `PointerCancel`）**：
   - 若全程 **`isDragging == false`**（即水平位移 `< 5` pt/DIP）：判定为**单击（Tap）**，翻转该项 `muted = !muted`；若解除静音时原记录音量为 `0%`，自动赋予安全恢复默认音量（**麦克风 `70%`、电脑音源 `60%`、发声设备 `40%`**）并记录 `preMuteVolume`；
   - 若 **`isDragging == true`**：立即刷新最后一次精确目标值 $V_{\text{next}}$ 并持久化。
4. **桌面滚轮精调兼容**：鼠标悬停在任一水位瓷片上滚动滚轮（复用 macOS `SliderScrollWheelBridge` / WinUI `PointerWheelChanged`），支持每格 `±2%` 无点击微调（`160 ms` 防抖落盘）。

---

## 3. 音量乘法级联模型、软限幅与全设备统一音量键

### 3.1 乘法级联公式与「硬件主音量 vs 数字增益」防双重衰减定理

设在线电脑音源集合为 $\{H_1, \dots, H_M\}$，发声设备集合为 $\{O_1, \dots, O_N\}$。任意音源 $H_i$ 经由发声设备 $O_j$ 播放到空气/耳道中的**总有效声学增益**定义为严格乘法级联：

$$\text{EffectiveGain}(H_i \to O_j) = \mathbb{I}(\neg\text{muted}(H_i)) \cdot \mathbb{I}(\neg\text{muted}(O_j)) \cdot \frac{\text{Vol}(H_i)}{100} \cdot \frac{\text{Vol}(O_j)}{100}$$

- **直观示例**：`Windows 音源 = 80%`，`MacBook 音源 = 60%`，第 3 栏仅开启 `Mac AirPods Pro = 20%`：
  - `Windows → AirPods Pro` 实际输出强度 = $80\% \times 20\% = \mathbf{16\%}$；
  - `MacBook → AirPods Pro` 实际输出强度 = $60\% \times 20\% = \mathbf{12\%}$。

> [!WARNING]
> **防双重衰减工程铁律（Hardware- vs Digital-Gain Split Invariant）**
> 在真实声卡与蓝牙耳机上，**严禁在把系统硬件端点音量设为 $\text{Vol}(O_j)$ 的同时，又在软件 PCM 混音总线里乘以一次 $\frac{\text{Vol}(O_j)}{100}$**——否则实际声学输出会退化为 $\frac{\text{Vol}(H_i)}{100} \times \left(\frac{\text{Vol}(O_j)}{100}\right)^2$（例如 `20%` 变成 `4%` 几乎无声）！

因此，每个输出设备 $O_j$ 的渲染管线必须按其**硬件音量能力（`OutputGainControlMode`）**严格二选一执行第 3 栏因子 $\frac{\text{Vol}(O_j)}{100}$：

| 发声设备类别 | `OutputGainControlMode` | 硬件 / OS 主音量层写入值 | 软件 PCM 混音总线数字乘子 $g_{\text{digital}}(H_i \to O_j)$ | 声学总增益乘积与优势 |
| :--- | :--- | :--- | :--- | :--- |
| **内置扬声器 / 3.5mm / USB 声卡 / AirPods / 蓝牙音响** | `.osEndpointHardware` | 写入该设备 CoreAudio `VirtualMainVolume` 或 WASAPI `IAudioEndpointVolume` = $\frac{\text{Vol}(O_j)}{100}$ | 仅乘音源比例：$\frac{\text{Vol}(H_i)}{100}$（带感知响度曲线微调或线性标量） | $\frac{\text{Vol}(H_i)}{100} \times \frac{\text{Vol}(O_j)}{100}$；保留最高 DAC 信噪比，且与 AirPods 耳机柄/系统音量 1:1 双向同步 |
| **Redmi G Pro 27U 智能屏（BLE / ADB 在线）** | `.smartMonitorBleAdb` | 复用 `MonitorController` 发送 BLE `VOLUME <Vol(O_j)>` 或 ADB `VolDirectTool`（HDMI/DP 数字输出锁定 `100%`） | 仅乘音源比例：$\frac{\text{Vol}(H_i)}{100}$ | $\frac{\text{Vol}(H_i)}{100} \times \frac{\text{Vol}(O_j)}{100}$；显示器功放模拟级控音，底噪最低 |
| **支持 DDC `VCP 0x62` 的外接显示器** | `.ddcHardwareVcp62` | 复用 `DdcSyncQueue` / `DdcMonitor` 写入归一化 `VCP 0x62 = Vol(O_j)` 及 `0x8D` 静音 | 仅乘音源比例：$\frac{\text{Vol}(H_i)}{100}$ | $\frac{\text{Vol}(H_i)}{100} \times \frac{\text{Vol}(O_j)}{100}$；完全收编现有 DDC 硬件音量能力 |
| **不支持 DDC `0x62` 且 OS 锁定数字满幅的 HDMI/DP 屏幕** | `.pureSoftwareDigital` | 硬件无接口（数字链路恒为 `1.0`） | 软件全量相乘：$\frac{\text{Vol}(H_i)}{100} \times \frac{\text{Vol}(O_j)}{100}$ | $\frac{\text{Vol}(H_i)}{100} \times \frac{\text{Vol}(O_j)}{100}$；让原本在 macOS 上灰掉无法调音的 HDMI/DP 显示器获得完整调音与音量键能力 |

*(注：为消除每 `5 ms` 帧拖动音量时的拉链爆音 Zipper Noise，软件数字乘子 $g_{\text{digital}}$ 在相邻音频帧间必须施加 **`5 ms` 逐样本线性斜坡插值 `LinearGainRamp`**。)*

### 3.2 混音求和总线与零延迟软限幅器（Soft Limiter）

当多台电脑（如 `Mac 100% + Win 100%`）同时汇入同一发声设备 $O_j$ 时，线性相加峰值可达 $+6\text{ dBFS}$（`2.0`），若直接截断（Hard Clip）会产生刺耳的奇次谐波破音。每路发声设备渲染总线末端内置极轻量 **`float32` 软膝包络限幅器（Soft-Knee Limiter）**：

1. **逐样本混音求和**：
   $$s[n] = \sum_{i \in \text{ActiveHosts}} \text{ramp}_i[n] \cdot x_i[n]$$
2. **快速峰值包络跟踪 + 软饱和压缩**：
   - 阈值 $T = 0.891$（$-1.0\text{ dBFS}$），天花板 $C = 0.989$（$-0.1\text{ dBFS}$），攻击时间 $\tau_{\text{atk}} = 0.5\text{ ms}$，释放时间 $\tau_{\text{rel}} = 50\text{ ms}$；
   - 当包络峰值 $\le T$ 时（占日常 `99%` 时间）：**`1.0` 恒等透传，零非线性失真**；
   - 当瞬态叠加超过 $T$ 时：平滑压控增益并在极端瞬态施加对称有界软曲线 $y = T + (C - T)\tanh\!\left(\frac{|s| - T}{C - T}\right)\text{sgn}(s)$，确保输出严格位于 $[-0.989, +0.989]$，耗时 `< 2 µs / 5ms 帧`。

### 3.3 全设备统一音量键语义、双向硬件同步与离线零延迟快径

1. **全网统一键盘音量键（加 / 减 / 静音）**：
   - 在**任何已连接的 Mac 或 Windows 设备**上按下键盘音量键（无修饰键），本机 `VolumeKeyInterceptor` / `AudioAwareVolumeKeys` 拦截事件，经 `VolumeStepAccelerator` 计算步进 $\Delta V \in \{\pm 2, \pm 4, \pm 10\}$（百分比）：
     - 若本机不是主控状态协调端或涉及对端发声设备，立即通过 TCP 控制面发送 `0x44 audioGlobalVolumeStep`；
     - **统一作用目标**：第 3 栏中**所有当前处于开启（`!muted`）状态的发声设备** $\{O_j \mid \neg\text{muted}(O_j)\}$ 同步按步进增减 $\text{Vol}(O_j) \leftarrow \text{clamp}(0, 100, \text{Vol}(O_j) + \Delta V)$，**保持第 2 栏各电脑音源之间的相对音量比例完全不变**！
     - **静音键（Mute）群组语义**：若当前存在至少 1 台开启的发声设备，记录当前激活集合快照 `lastActiveOutputSet` 并将它们全部置为静音；再次按下静音键时，将 `lastActiveOutputSet` 原样恢复开启。
   - **统一 Liquid Glass HUD 反馈**：在按键发生所在主机的当前屏幕弹出 `VolumeHUD`（`288 × 68` 胶囊）：
     - 仅 1 台发声设备开启时，标题显示该设备名（如 `"AirPods Pro"` 或 `"Redmi 27U"`）及其精确百分比；
     - 多台（$K \ge 2$）发声设备同时开启时，标题显示 **`"混合输出 · K 路"`**，数值显示激活设备的算术平均百分比。
   - **原生系统音量逃生门**：保留现有 `VolumeKeyPolicy` 约定——按住 **`⌥ Option + 音量键`（macOS）** 或 **`Alt + 音量键`（Windows）** 时不拦截，原样透传给本地操作系统。
2. **AirPods 耳机柄 / 蓝牙物理按键 / 系统音量双向同步**：
   - 各主机监听本地每个输出端点的音量与静音属性变更（macOS CoreAudio `kAudioHardwareServiceDeviceProperty_VirtualMainVolume` + `kAudioDevicePropertyMute`；Windows `IAudioEndpointVolumeCallback::OnNotify`；Redmi BLE 主动上报 `BleProtocol.Response.volume/muted`）。
   - **回声抑制令牌（Self-Write Echo Guard）**：MiDisplay 主动写硬件音量时记录 `(deviceUid, targetVol, expireAt = now + 250ms)`；窗口期内收到数值差 `≤ 2%` 的系统回调视为自身回显忽略；窗口期外的外部变化（如手指滑动 AirPods 耳机柄或扭动 USB 声卡物理旋钮）立即反向更新第 3 栏对应瓷片并广播 `0x43 audioTileMutation` 同步全网。
3. **单机离线 / 本机单路满幅直通快径（Zero-Latency Direct Path）**：
   - 当满足以下全部条件时，音频引擎自动处于 **`DirectHardwareBypass`** 模式：
     1. 当前无跨机音源流入本机，也无对端主机订阅本机系统音源；
     2. 本机在第 3 栏开启的发声设备仅有系统当前默认输出设备 1 路（或 `0` 路静音）；
     3. 本机第 2 栏音源音量为 `100%`（无需软件压低本机比例）。
   - 在 `DirectHardwareBypass` 下，**不启动任何 Process Tap / Loopback 采集线程，不分配混音环形缓冲区**，键盘音量键与第 3 栏瓷片直接读写系统端点或 DDC/BLE 硬件音量，**附加音频延迟严格为 `0.0 ms`，CPU 占用为 `0.0%`**；一旦对端上线订阅或用户在第 3 栏勾选第 2 个本地发声设备 / 拉低本机音源比例 `< 100%`，在 `< 25 ms` 内无感热切入 `ManagedMixerGraph` 模式。

---

## 4. 双端底层音频引擎：采集、定向渲染、虚拟麦桥接与防社死保护（$0）

### 4.1 系统音源采集与本机防重放/闭嘴架构

#### 4.1.1 macOS 端：`AudioHardwareCreateProcessTap`（macOS 14.2+）与 13.0–14.1 兼容边界

1. **排除自身进程的零回环全局采集（`#available(macOS 14.2, *)`）**：
   - 通过 `AudioObjectGetPropertyData` 查询 `kAudioHardwarePropertyTranslatePIDToProcessObject`（`'id2p'`），将 `ProcessInfo.processInfo.processIdentifier` 转换为 MiDisplay 自身的 CoreAudio 进程对象 `myProcessObjectID: AudioObjectID`。
   - 构造私有立体声全局分流器（严禁把 MiDisplay 自身的 `AUHAL` 渲染流再次录进音源，从物理上根除跨机双向混音自激啸叫）：
     ```swift
     if #available(macOS 14.2, *) {
         let tapDesc = CATapDescription(stereoGlobalTapButExcludeProcesses: [myProcessObjectID])
         tapDesc.name = "MiDisplay System Audio Tap"
         tapDesc.uuid = UUID()
         tapDesc.isPrivate = true
         // 核心能力：当 MiDisplay 读取 Tap 时自动静默其他 App 向默认硬件的原始直出，
         // 而被排除在外的 MiDisplay 自身 AUHAL 渲染流仍可自由向任意本地设备输出！
         // 若 MiDisplay 退出或停止 Tap，系统内核自动恢复原生直出，零卡死静音风险。
         tapDesc.muteBehavior = shouldSuppressNativeDirectOut ? .mutedWhenTapped : .unmuted
         var tapObjectID: AudioObjectID = kAudioObjectUnknown
         let status = AudioHardwareCreateProcessTap(tapDesc, &tapObjectID)
         // ...
     }
     ```
   - 使用 `AudioHardwareCreateAggregateDevice` 创建仅进程内可见的私有聚合设备（`kAudioAggregateDeviceIsPrivateKey: true`、`kAudioAggregateDeviceTapAutoStartKey: true`、`kAudioAggregateDeviceTapListKey: [[kAudioSubTapUIDKey: tapDesc.uuid.uuidString, kAudioSubTapDriftCompensationKey: true]]`），挂载输入 `AudioDeviceIOProcID` 以 `240 frames @ 48 kHz`（`5 ms`）读取 `Float32` 立体声 PCM。
   - **本机闭嘴与多路独立比例原理**：只要处于 `ManagedMixerGraph` 模式（例如：Mac 音源只送往 Windows 音响而 Mac 本机所有发声设备均静音；或 Mac 同时开启 `AirPods + Redmi 27U` 双设备；或 `Vol(Mac) = 60% < 100%`），即置 `muteBehavior = .mutedWhenTapped`。此时 Safari / Apple Music 等所有其他进程的原始直出被内核无损静默，统一改由被排除在 Tap 之外的 MiDisplay `AUHAL` 渲染器按精确级联增益送往第 3 栏勾选的本地设备（若本机勾选 `0` 个设备，则本机 `0` 路 `AUHAL` 运行，实现完美的「本机彻底闭嘴、声音仅在对端响起」）。
   - **签名与 TCC 权限配置**：在 [`build.sh`](../build.sh) 生成的 `Contents/Info.plist` 中新增：
     - `NSAudioCaptureUsageDescription`：`"采集本机系统音频以便在跨设备音频混合器中流式播放至已配对电脑或发声设备。"`
     - `NSMicrophoneUsageDescription`：`"采集您选定的麦克风以便在跨设备音频混合器中共享至已配对电脑。"`
     得益于 `build.sh` 稳定的 `subject.OU` Designated Requirement，用户首次点亮跨机音源授权一次后，后续自动更新永久免重授。
2. **macOS 13.0–14.1 兼容降级边界（诚实透明契约）**：
   - 二进制保持 `-target <arch>-apple-macos13.0` 正常启动运行：
     - **100% 可用能力**：第 1 栏麦克风采集与跨机收发、第 3 栏接收 Windows 音源并在 Mac 任意设备通过 `AUHAL` 定向播放、DDC `0x62` / Redmi BLE/ADB 硬件控音、跨机统一键盘音量键与 HUD。
     - **Mac 系统音源采集降级策略**：运行时检测 `#unavailable(macOS 14.2)` 时，自动扫描本机是否已安装免费开源虚拟声卡 `BlackHole 2ch`；若已安装且设为系统输出则从 `BlackHole 2ch` 采集并由 `AUHAL` 分发至真实物理设备；若未安装，第 2 栏 Mac 音源瓷片置为只读本机态并显示精简副标题 `"跨机发送需 macOS 14.2+"`。

#### 4.1.2 Windows 端：`VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK` 与三级本机闭嘴方案

1. **排除自身进程树的原生采集（Windows 10 Build 19041 / 2004+ & Windows 11）**：
   - 基于 `MonitorSwitch.vcxproj` 已配置的 `WindowsTargetPlatformVersion = 10.0.22621.0`，包含 `<audioclientactivationparams.h>` 并链接 `mmdevapi.lib` + `avrt.lib`：
     - 设置 `AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS { .TargetProcessId = GetCurrentProcessId(), .ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE }`；
     - 调用 `ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &propVariant, completionHandler, &asyncOp)`；
     - 以 `48 kHz / 2ch / Float32`（`AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM`，周期 `5 ms` 或 `10 ms` 切分 `240` 样本块）采集除 `MiDisplay.exe` 进程树以外的所有 Windows 应用音频，彻底杜绝接收到的 Mac 音频在 Windows 播放后又被录回 Mac 的回环啸叫。
2. **当 Windows 音源开启但 Windows 本机发声设备关闭（或需独立压低比例）时的三级本机闭嘴方案**：
   由于 Windows `audiodg.exe` 没有 macOS `.mutedWhenTapped` 的单标志原语（且对各应用调 `ISimpleAudioVolume::SetMute(TRUE)` 会发生在 Loopback 分流点之前导致采集流一并归零），采用**零未签名驱动的三级渐进闭嘴状态机**：
   - **第一级（默认物理端点 `IAudioEndpointVolume` 后级硬件静音探针）**：
     当 Windows 默认物理输出设备在第 3 栏处于**静音关闭**态（例如所有声音只送往 Mac 的 AirPods）时，先将当前端点原始静音位写入崩溃恢复注册表项 `HKCU\Software\Wuhan\MiDisplay\AudioMuteRecovery`（下次启动或异常退出重启时自动比对恢复，防断电死锁静音），随后调用默认物理端点的 `IAudioEndpointVolume::SetMute(TRUE)`，并运行 **`60 ms` Loopback 能量存活探针（`LoopbackMuteSurvivabilityProbe`）**：在绝大多数标准 HDAudio / USB Audio / 蓝牙端点上，`IAudioEndpointVolume` 作用于软件混音器之后的硬件主控级，`PROCESS_LOOPBACK` 仍继续输出满幅数字 PCM，而物理扬声器 `100%` 彻底静音！
   - **第二级（外接显示器 DDC `0x8D`/`0x62` 与 Redmi BLE/ADB 硬件功放闭嘴）**：
     若当前 Windows 默认输出是 HDMI / DisplayPort 外接显示器（部分显卡 HDMI 音频驱动将 `IAudioEndpointVolume` 耦合在软件混音前），系统保持 Windows 数字端点 `Unmuted` 以保障 `PROCESS_LOOPBACK` 满幅采集，直接通过现有 `DdcMonitor::SetMuteAsync`（`VCP 0x8D=1` 或 `0x62=0`）或 Redmi BLE `MUTE` 将显示器物理功放静音。
   - **第三级（已安装免费 WHQL 签名虚拟接收端自动驻泊 + 诚实非侵入引导）**：
     若第一级探针检测到某特殊声卡驱动在端点静音后切断了 Loopback 数字流（或用户同时希望「默认扬声器 A 关闭，而 Windows 上的第二副耳机 B 开启」），音频引擎自动枚举本机已安装的免费微软签名虚拟播放端点（按优先级识别：`VB-Audio Virtual Cable ("CABLE Input")`、`Steam Streaming Speakers`、`Voicemeeter Input`），若存在则作为静音数字汇入宿；若未安装，绝不私自安装驱动，仅在设置页「音频混合器」卡片及该受限场景下于栏底展示极轻一行提示 `"提示：安装免费签名虚拟声卡 VB-Cable 可在独立静默本机默认声卡时保持跨机采集"`。

### 4.2 不改系统默认输出设备的定向渲染与采样率热切换

MiDisplay **在常规跨机/多路并发播放中绝不篡改用户操作系统的默认音频输出设备**，而是为第 3 栏每一个开启的本地物理发声设备创建独立绑定的渲染实例：

1. **macOS 定向渲染（CoreAudio `AUHAL`）**：
   - 实例化 `AudioComponentDescription(componentType: kAudioUnitType_Output, componentSubType: kAudioUnitSubType_HALOutput, componentManufacturer: kAudioUnitManufacturer_Apple)`；
   - 通过 `AudioUnitSetProperty(..., kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &targetAudioDeviceID, ...)` 直接锁定目标 `AudioDeviceID`；
   - 输入侧（`kAudioUnitScope_Input, bus 0`）统一配置为 `48000 Hz / Float32 Non-Interleaved`（与设备物理声道数匹配：`2ch` 或单声道 `1ch`），利用 `AUHAL` 内置高质量采样率转换器对接 `44.1 / 48 / 96 kHz` 硬件；
   - **AirPods `A2DP ↔ HFP/mSBC` 热切换防变调/防崩溃状态机**：
     当第 1 栏启用 AirPods 麦克风或第三方会议软件打开蓝牙麦时，macOS 会将 AirPods 输出流在后台从 `A2DP (48 kHz 立体声)` 瞬时重配为 `HFP/SCO (16 kHz 或 24 kHz 单声道)`。每个 `AUHALOutputSink` 必须通过 `AudioObjectAddPropertyListenerBlock` 监听绑定设备的：
     - `kAudioDevicePropertyNominalSampleRate`
     - `kAudioDevicePropertyStreamConfiguration`（`kAudioObjectPropertyScopeOutput`）
     - `kAudioDevicePropertyDeviceIsAlive`
     收到格式变更通知后，在独立音频控制串行队列（非 IOProc 回调内！）执行 `AudioOutputUnitStop` → `AudioUnitUninitialize` → 重新查询物理声道数（若变为 `1ch`，渲染混音器自动启用 $0.5 \times (L + R)$ 立体声等功率下混）→ 重新设置 `kAudioUnitProperty_StreamFormat` → `AudioUnitInitialize` → `AudioOutputUnitStart`（全程 `< 40 ms`，零变调、零 `kAudioUnitErr_FormatNotSupported` 崩溃）。
2. **Windows 定向渲染（WASAPI Shared Mode 指定 `IMMDevice`）**：
   - 通过 `IMMDeviceEnumerator::GetDevice(pwstrEndpointId, &pDevice)` 直接打开指定非默认 `IMMDevice`（绝不调用未公开 `IPolicyConfig::SetDefaultEndpoint` 去抢占用户的系统默认设备）；
   - 调用 `pDevice->Activate(__uuidof(IAudioClient), ...)`，以 `AUDCLNT_SHAREMODE_SHARED` + `AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM` 初始化 `48 kHz / 2ch / Float32`（`hnsBufferDuration = 20 ms`），由 Windows 内核混音引擎自动与该设备上的本地声音无损叠加；
   - 捕获 `AUDCLNT_E_DEVICE_INVALIDATED` / `AUDCLNT_E_RESOURCES_INVALIDATED` 错误码，在蓝牙配置切换（A2DP ↔ Hands-Free AG）时自动重激活 `IAudioClient`。

### 4.3 单麦克风跨机多电脑分发架构（$0 方案）

当用户在第 1 栏选定唯一主麦克风 $M^*$（物理归属于源主机 $H_{\text{src}}$），并在下层 2 列电脑网格中勾选了接收电脑集合 $\mathcal{R} \subseteq \{H_1, \dots, H_M\}$ 时：

1. **源主机 $H_{\text{src}}$ 物理采集与统一前处理**：
   - macOS 使用 Input Mode `AUHAL`（启用 Bus 1 Input、禁用 Bus 0 Output，绑定选定输入 `AudioDeviceID`）；Windows 使用 WASAPI Shared Mode `eCapture` 打开选定麦克风 `IMMDevice`；
   - 采集流统一重采样为 `48 kHz / 1ch（单声道语音主干，或双声道降混） / Float32`，按顺序流经：
     **① WebRTC AEC3 回声消除与轻度降噪（仅外放激活时） → ② 主麦软件增益乘子 $\frac{\text{Vol}(M^*)}{100}$（支持 `0–100%` 平滑斜坡）与全局闭麦门控（`micMuted` 时输出纯零静音帧） → ③ 软限幅防爆麦**。
2. **本机防串麦的「硬件 ADC 静音陷阱」规避（关键细节）**：
   - 若源主机 $H_{\text{src}}$ **未被勾选**在接收集合 $\mathcal{R}$ 中（例如：用户坐在桌前用 MacBook 麦克风跟 Windows 上的游戏队友说话，同时不想让 MacBook 上的腾讯会议听到）：
     - **严禁调用操作系统 API 将该物理麦克风的硬件输入音量（ADC Master Input Volume）设为 Mute/0**——否则 MiDisplay 自己从该麦克风采集发往 Windows 的音频也会变成死寂！
     - **正确行为**：物理麦克风硬件输入保持正常采集，仅向已勾选的对端主机 $H_{\text{dst}} \in \mathcal{R}$ 发送 UDP 麦克风流；若本机安装了虚拟麦克风桥（`BlackHole` / `VB-Cable`）供会议软件固定选用，则向本机虚拟麦写入静音帧实现彻底本机软隔离（若本机未装虚拟麦，在网格关闭本机时于格内副标题诚实提示 `"物理直连麦需在会议软件选虚拟麦隔离"`）。
3. **跨机接收电脑 $H_{\text{dst}} \in \mathcal{R}$ 的 $0 虚拟麦克风注入**：
   - 音频引擎在启动及设备热插拔时自动扫描本机已安装的免费签名虚拟音频环回设备（虚拟声卡的「播放端 Render Endpoint」写入后，其配对「录音端 Capture Endpoint」即刻成为任何游戏、微信、Zoom、Teams、Discord 可选的麦克风）：
     - **Windows 自动匹配白名单**（按优先级）：
       1. `VB-Audio Virtual Cable`：写入播放端点 `"CABLE Input (VB-Audio Virtual Cable)"` → 用户在应用内选麦克风 `"CABLE Output"`；
       2. `VB-Audio Voicemeeter`：写入 `"VoiceMeeter Aux Input"` / `"VoiceMeeter Input"`；
       3. `Virtual Audio Cable (VAC)`：写入 `"Line 1 (Virtual Audio Cable)"`。
     - **macOS 自动匹配白名单与自研演进**：
       1. 现成开源零门槛：`BlackHole 2ch` / `BlackHole 16ch`（Existential Audio GPL/免费安装包）或 `VB-Cable` macOS 版；
       2. **后续可选用户态无内核签名扩展（Phase 5.2 演进预留）**：macOS CoreAudio `AudioServerPlugIn`（`.driver` 放入 `/Library/Audio/Plug-Ins/HAL/`）属于纯用户态 `coreaudiod` 插件，**无需付费 Apple Developer Kext / DriverKit 权限**，可在后续迭代提供一键免第三方安装的 `"MiDisplay Virtual Mic"`。
   - **未安装虚拟麦时的非侵入引导**：若用户在 2 列网格中点亮某台对端电脑 $H_{\text{dst}}$，但 $H_{\text{dst}}$ 尚未检测到任何虚拟音频桥接设备，该电脑格显示柔和提醒角标，并在设置页「多机协同 / 音频」提供一键打开官方免费下载指引与配置检验按钮（检测安装后无需重启即刻热绑定）。

### 4.4 耳机摘下/断连「防社死」硬保护状态机

办公室、图书馆或深夜居家场景下，耳机断电或摘下断连后声音突然切回笔记本扬声器外放是最高优先级的用户体验红线。

```mermaid
stateDiagram-v2
    [*] --> HeadphoneActive: 第 3 栏耳机设备点亮发声

    HeadphoneActive --> DisconnectedGuard: 收到硬件离线或拔出事件 (< 5ms, CoreAudio / WASAPI)

    state "防社死静音挂起态 (SuspendedOffline)" as DisconnectedGuard {
        [*] --> HaltRender
        HaltRender: 1. 立即销毁/停止该设备 AUHAL / WASAPI 渲染流
        HaltRender: 2. 强制将该瓷片置为 muted=true, state=SuspendedOffline
        HaltRender: 3. 严禁自动点亮 BuiltInSpeaker 或任何未勾选外放设备！
        HaltRender: 4. 若该主机已无其他激活发声设备，立即锁定本机音源闭嘴保护
        HaltRender: 5. 广播 0x41 + 0x42 通知全网更新 UI 为「已断连挂起」
    }

    DisconnectedGuard --> ReconnectedStandby: 耳机重新戴上/重连上线
    ReconnectedStandby: 恢复设备在线态但默认保持静音（或仅在 15s 瞬断窗口内软渐入恢复）
```

- **耳机/私密设备精确分类器（`isPersonalHeadphoneOutput`）**：
  - **macOS**：`transport == .bluetooth` 且设备名称/数据源含 `AirPods / Headphones / Headset / Buds / Beats / WH- / WF-`，或内置声卡 `kAudioDevicePropertyDataSource` 等于 `'hdpn'`（3.5mm 耳机孔），或 USB 设备含 `Headset / Headphone` 描述符。
  - **Windows**：`PKEY_AudioEndpoint_FormFactor` 为 `Headphones (3)` 或 `Headset (5)`，或蓝牙/USB 耳机端点。
- **双重保险拦截默认输出漂移**：当耳机断连瞬间，操作系统（macOS / Windows）会自动把**系统默认输出设备**回退到内置扬声器（`BuiltInSpeaker`）。由于内置扬声器在第 3 栏原本处于 **`muted == true`（未开启）** 状态：
  1. 跨机接收流因为绑定在已销毁的耳机 `AudioDeviceID` / `IMMDevice` 上，**绝不会漂移到内置扬声器**；
  2. 若本机此前处于 `DirectHardwareBypass`（单机直通用 AirPods 听本机音乐），耳机断连触发 `SystemAudioOutputMonitor` / `IMMNotificationClient` 检测到默认输出突变为**未在第 3 栏开启的内置扬声器**，守护进程在 **`< 10 ms` 内立即切入静音保护**（macOS 激活 `CATapMutedWhenTapped` 或将回退后的内置扬声器系统静音并弹出 `VolumeHUD` `"耳机已断开 · 已自动静音防外放"`），彻底终结社死隐患！

---

## 5. 外放自动声学回声消除（WebRTC AEC3 跨平台静态集成）

### 5.1 问题建模与 WebRTC AEC3 选型依据

当用户使用**耳机麦克风、笔记本内置麦克风或桌面 USB 麦克风**收音，同时在第 3 栏开启了**笔记本内置扬声器、桌面音响或显示器扬声器**外放时，外放声波经桌面与墙壁反射进入麦克风，会导致对端会议参与者听到自己的刺耳回声（甚至跨机语音自激）。

为什么操作系统自带的硬件/通话 AEC 无法解决本场景？
1. **跨设备参考流盲区**：若麦克风插在 `MacBook` 上，而外放声音从同一张桌子上的 `Windows 桌面音响` 或 `Redmi 27U` 发出，macOS 原生 `kAudioUnitSubType_VoiceProcessingIO` 完全拿不到 Windows 音响播放的参考信号，且 `VoiceProcessingIO` 会强行把 macOS 本地所有音乐压成单声道电话音质并强拉系统 Ducking；
2. **大延迟与双机晶振漂移**：跨机网络缓冲 + 蓝牙/HDMI 链路延迟可达 `60–350 ms`，且采集端与外放端分属两颗独立声卡晶振（存在 `±20~100 ppm` 频率微漂移）。

因此，本项目统一在音频引擎内部静态集成工业界标杆 **WebRTC AudioProcessing `AEC3`（BSD-3-Clause 开源免费协议）**：
- **零版权与零动态库成本**：BSD-3-Clause 允许商用与免费分发，仅抽取纯 C++ 核心模块（`aec3/`、`ns/` 轻度稳态降噪、`high_pass_filter` 及 `rtc_base` SIMD 数学层，源码体积 `< 1.5 MB`，编译后单架构静态体积 `~280 KB`），无需携带庞大的完整 WebRTC 引擎，无需外部 `.dylib` / `.dll`。
- **大延迟与抗漂移能力**：AEC3 内置基于下采样能量包络互相关的 **`RenderDelayDetector`**（配置 `num_filters = 32` 线性分区块频域自适应滤波 + 可扩展至 **`250–500 ms`** 的 `RenderDelayBuffer` 搜索窗口）与 `EchoPathVariability` 跟踪器，配合接收端 PI-ASRC 消除时钟漂移后，可稳定收敛同机与跨机桌面外放回声（典型 ERLE 回声损耗增强 `≥ 25–35 dB`）。

### 5.2 同机与跨机外放参考流（Render Reference Bus）数据流

```mermaid
flowchart LR
    subgraph Sources["全网活跃音源 (48kHz)"]
        S_Mac["Mac 音源流 S_mac"]
        S_Win["Win 音源流 S_win"]
    end

    subgraph RefBus["麦克风宿主端：外放参考流重构器"]
        R_Calc["仅汇总第 3 栏非耳机外放设备 O_loud 混音参考流 R_ref(t)"]
        FifoR["10ms (480 samples) 帧对齐 FIFO"]
    end

    subgraph AEC3Core["WebRTC AEC3 (48kHz 3-Band Split)"]
        HPF["80Hz 高通滤波"]
        Analyze["AnalyzeRender(R_ref)"]
        DelayEst["RenderDelayBuffer (0~500ms 自动对齐)"]
        Filter["32-Block 分区频域自适应滤波 + NLP 残余抑制"]
    end

    MicRaw["物理麦克风采集流 (48kHz 10ms 帧)"] --> HPF --> Filter
    S_Mac & S_Win --> R_Calc --> FifoR --> Analyze --> DelayEst --> Filter
    Filter --> CleanMic["纯净无回声麦克风流 -> 本机与跨机虚拟麦分发"]
```

- **同机外放参考流**：当外放设备（如 Mac 扬声器或直连 Mac 的显示器）就挂在当前麦克风所在主机 $H_{\text{mic}}$ 上时，直接从本地 `OutputRenderBus` 送往 `AUHAL` / WASAPI 的环形缓冲区镜像复制 `10 ms`（`480 samples @ 48 kHz`）帧喂入 `AnalyzeRender`，并传入本地声卡硬件输出延迟提示 `stream_delay_ms`。
- **跨机同桌外放参考流**：当麦克风挂在 $H_{\text{mic}}$（如 Mac），而外放音响挂在对端主机 $H_{\text{spk}}$（如同一张办公桌上的 Windows 音响）时，只要 AEC3 处于激活态，$H_{\text{mic}}$ 通过 `0x45 audioStreamSubscription` 自动订阅活跃音源流，按当前第 3 栏外放增益权重在本地重构出房间总外放参考流 $R_{\text{ref}}(t)$ 喂入 `AnalyzeRender`，由 AEC3 的 `RenderDelayBuffer` 自动锁定跨机播放延迟并滤除声学串音！

### 5.3 零配置智能启停规则与蓝牙 HFP 物理边界

1. **零配置自动启停判定公式**（不在托盘三栏内增加任何多余开关）：
   $$\text{Aec3Active} = (\text{activeMicId} \neq \text{nil}) \;\land\; (\neg\text{micMuted}) \;\land\; \bigl(\exists\, O_j \in \text{ActiveOutputs}:\; \neg O_j.\text{isPersonalHeadphoneOutput}\bigr) \;\land\; \text{settings.autoSpeakerAecEnabled}$$
   - **纯耳机模式（如仅开启 AirPods Pro / 有线耳机）**：$\text{Aec3Active} = \text{false}$，**100% 硬旁路（0 CPU 占用、0 算法延迟、100% 麦克风原声频响无损）**；
   - **外放介入模式（开启了任意内置扬声器 / 桌面音响 / 显示器扬声器且正在收音）**：自动懒加载初始化 `MdAec3Handle` 并平滑切入回声消除（切入/切出施加 `15 ms` 交叉淡入淡出防咔哒声）；
   - **高级设置兜底开关**：在「设置 → 通用与快捷键 → 音频混合器」中提供 1 项 `InkToggle`：**「外放时自动消除麦克风回声」**（持久化键：macOS `MiDisplay.audio.autoSpeakerAec` / Windows `HKCU\...\AutoSpeakerAec`，默认 `true`；专业声卡自带硬件 DSP 的用户可手动关闭）。
2. **蓝牙 HFP/SCO 有损麦克风在双讲（Double-Talk）下的客观物理边界**：
   - 当用户将 **AirPods / 蓝牙耳机的麦克风**选为第 1 栏唯一主麦，且同时开启桌面外放音响时，蓝牙链路工作在 `HFP / mSBC`（`16/24 kHz` 有损子带编码 + 耳机固件内置非线性 AGC/降噪 + 无线包抖动）。
   - **单讲期（外放响、人不说话）**：AEC3 的非线性处理器（NLP）与舒适噪声生成仍能有效压制绝大部分外放串音，防止对端听到回声；
   - **双讲期（外放高音量播放的同时人开口说话）**：蓝牙 HFP 编解码与耳机内置 AGC 破坏了声学路径的严格时不变线性假设，线性滤波器收敛上限受限（约 `10–15 dB`），NLP 为保护人声不吞字可能残留轻微背景音乐尾音，或触发轻度语音护航压低（Soft Comfort Ducking）。最佳体验建议为：**外放时优先选用笔记本内置麦或有线/USB 麦；戴 AirPods 时直接用 AirPods 听声（自动 0 算力无损旁路）**。

### 5.4 双端无外部依赖静态编译桥接规范

- **目录与 C ABI 封装**：在仓库内置精简源码 `third_party/webrtc_aec3/`，对外仅暴露纯 C 头文件 `third_party/webrtc_aec3/include/midisplay_aec3.h`（及 `module.modulemap` 供 Swift 直接 `import MiDisplayAEC3`）：
  ```c
  // third_party/webrtc_aec3/include/midisplay_aec3.h
  #pragma once
  #include <stdint.h>
  #ifdef __cplusplus
  extern "C" {
  #endif

  typedef struct MdAec3Opaque MdAec3Handle;

  // 固定工作于 48000 Hz, 10ms 帧 = 480 float32 样本 (范围 [-1.0f, +1.0f])
  MdAec3Handle* md_aec3_create(int sample_rate_hz, int render_channels, int capture_channels);
  void md_aec3_destroy(MdAec3Handle* handle);
  void md_aec3_reset(MdAec3Handle* handle);
  void md_aec3_set_stream_delay_ms(MdAec3Handle* handle, int delay_ms);
  // 喂入 10ms 外放参考混音帧 (interleaved float32, 480 * render_channels)
  void md_aec3_analyze_render(MdAec3Handle* handle, const float* render_10ms);
  // 原地处理 10ms 麦克风采集帧 (interleaved float32, 480 * capture_channels)
  void md_aec3_process_capture(MdAec3Handle* handle, float* capture_10ms, int is_saturated);
  // 读取诊断指标（估计延迟 ms 与 ERLE dB）
  void md_aec3_get_metrics(const MdAec3Handle* handle, int* out_delay_ms, float* out_erle_db);

  #ifdef __cplusplus
  }
  #endif
  ```
- **macOS 无 Xcode 直编（`scripts/build-aec3-macos.sh` → `build.sh` & `test.sh`）**：
  - 使用 `xcrun clang++ -std=c++17 -O3 -fno-exceptions -fno-rtti -DNDEBUG -target "${arch}-apple-macos13.0"`（`arm64` 自动开启 `-DWEBRTC_HAS_NEON`，`x86_64` 开启 SSE2）将 `.cc` 编译并由 `libtool -static` 归档为 `build/aec3/libmidisplay_aec3_${arch}.a`（按源码树 SHA-256 缓存，日常改 Swift 代码重编耗时 **`0.0s`**）；
  - `swiftc` 仅追加 `-I third_party/webrtc_aec3/include -L build/aec3 -lmidisplay_aec3_${arch} -lc++`，**主二进制 `Contents/MacOS/MiDisplay` 保持单一静态链接 Mach-O，零额外 `.dylib`，现有分层 `codesign` 逻辑一行不改**。
- **Windows 自包含直编（`windows/MonitorSwitch.vcxproj`）**：
  - 将 `third_party/webrtc_aec3/src/*.cc` 以 `<PrecompiledHeader>NotUsing</PrecompiledHeader>` + `/O2 /DWEBRTC_WIN` 直接编入 `MiDisplay.exe`（或子静态库 `.lib`），零额外 `.dll`。

---

## 6. 低延迟网络协议、免分片 UDP 媒体帧与时钟同步（ASRC）

### 6.1 控制面协议（复用 `PeerLink` TCP `49528`，操作码 `0x40–0x46`）

控制面完全复用现有 `PeerConnectionEngine` / `PeerLink::Manager` 的 `49528` TCP 控制信道（12 字节大端 `PeerFrameHeader` + UTF-8 JSON 载荷）。分配全新 **`0x40–0x46`** 消息段，与现有 Phase 2 (`0x01–0x15`)、Phase 3 (`0x20–0x2C`)、Phase 4 Soft KVM (`0x30–0x34`) **零冲突**，且旧版节点遇到未知 `msgType` 会安全忽略而不丢连接：

| `msgType` | 枚举名（Swift / C++） | 方向与触发时机 | JSON 载荷核心字段与职责 |
| :--- | :--- | :--- | :--- |
| **`0x40`** | `audioSessionHello` / `AudioSessionHello` | TCP Control 握手就绪后双向立即互发 | `{ v: 1, hostId, hostShortId: uint32, udpMediaPort: 49530, sessionKeyHex: "32位随机128-bit十六进制", capabilities: ["pcm16_5ms", "dtx", "aec3", "opus_opt"], osVersion }`：协商独立 UDP 媒体端口、短主机 ID 与会话鉴别密钥 |
| **`0x41`** | `audioCatalogSync` / `AudioCatalogSync` | 建链初同步 + 本地声卡/蓝牙/虚拟麦热插拔时增量广播 | `{ hostId, catalogRev: uint64, hasVirtualMicSink: bool, virtualMicName, mics: [AudioDeviceDesc], outputs: [AudioDeviceDesc] }`：同步该主机全部可用输入/输出设备清单与能力（硬件调音支持、是否耳机、在线状态） |
| **`0x42`** | `audioMixerStateSync` / `AudioMixerStateSync` | 建链全量对账 + 结构性路由切换（换麦、开关接收电脑、耳机断连挂起） | `{ stateEpoch: uint64, writerHostId, activeMicId, micMuted, micVolume, micReceiverHostIds: [], hostStates: {}, outputStates: {} }`：三栏完整分布式状态快照 |
| **`0x43`** | `audioTileMutation` / `AudioTileMutation` | 用户按住瓷片横向拖动（`20 Hz` / `50 ms` 节流）或单击静音 | `{ entityKind: "mic"\|"host"\|"output", entityId, volume: 0..100, muted: bool, lamportSeq: uint64, writerHostId }`：极小单字段增量包（`< 140 B`），保障跨机拖动丝滑跟手 |
| **`0x44`** | `audioGlobalVolumeStep` / `AudioGlobalVolumeStep` | 任意连接主机按下键盘音量加/减/静音键 | `{ senderHostId, action: "up"\|"down"\|"mute", deltaPct: int, eventId: uint64 }`：全网同步步进第 3 栏所有激活发声设备音量 |
| **`0x45`** | `audioStreamSubscription` / `AudioStreamSubscription` | 路由矩阵或 AEC3 状态变化时，接收方发往源主机 | `{ subscriberHostId, wantSystemAudio: bool, wantActiveMic: bool, targetUdpPort: uint16 }`：**按需拉流门控——当 `wantSystemAudio == false` 时，源主机绝不向网络发送半个 UDP 音频包** |
| **`0x46`** | `audioDiagnosticStats` / `AudioDiagnosticStats` | 每 `5000 ms` 低频可选遥测（仅开启音频流时） | `{ hostId, jitterMs, packetLossPermille, asrcRatioPpm, ringLevelMs, aecDelayMs, aecErleDb }`：供「设置 → 诊断日志」排障 |

**多机并发拖动无冲突一致性（Per-Entity Hybrid LWW）**：
- 每条可调实体（全局 `ActiveMicSelection`、每个 `HostSource[hostId]`、每个 `OutputDevice[deviceUid]`、每个 `MicReceiver[hostId]`）独立维护版本戳 `(lamportSeq: UInt64, writerHostId: String)`；
- 收到远端变更时，仅当 `(remote.lamportSeq, remote.writerHostId) > (local.lamportSeq, local.writerHostId)`（字典序打破平局）时覆盖该实体——因此用户在 Mac 上拖音量与另一端蓝牙耳机柄同时发回硬件音量事件**互不回滚其他栏位**。

### 6.2 媒体面协议（独立 UDP `49530` + `5 ms` 免 IP 分片帧设计）

> [!CAUTION]
> **严禁在 `49528` TCP 控制信道上混传实时 PCM 音频流，也严禁发送超过 `1472 B` 的单包立体声 `10 ms` UDP 帧！**
> 1. **Soft KVM 隔离**：TCP `49528` 承载 `0x32 KvmInputBatch` `1000 Hz` 鼠标跨屏流，一旦混入音频包，Wi-Fi 偶发丢包引发的 TCP 队头阻塞（Head-of-Line Blocking）会立刻导致跨屏鼠标卡顿跳帧。因此音频媒体面**必须使用独立双栈 UDP Socket（默认端口 `49530`，冲突时自动递增并经 `0x40` 通告）**，设置 `SO_NET_SERVICE_TYPE = NET_SERVICE_TYPE_VO` / `IPTOS_LOWDELAY`（DSCP `EF 46`）。
> 2. **以太网 MTU 分片陷阱规避**：`48 kHz / 2ch / 16-bit` 若按 `10 ms`（`480 samples`）打包，仅 PCM 净荷就达 `480 × 2 × 2 = 1920 Bytes`，加上 IP/UDP 与媒体头达 **`1980 Bytes > 1500 Bytes` 标准以太网 MTU**，会导致每个音频包都被内核强行拆成 2 个 IP 分片，丢包率翻倍且部分路由器限速 IP 分片！
> 3. **最优解（`10 ms = 480 samples` DSP 逻辑帧拆分为 2 个 `5 ms = 240 samples @ 48 kHz` 免分片 UDP 子包；单声道麦克风可直接发 `10 ms = 480 samples = 960 B` 单包）**：立体声 `5 ms` `16-bit PCM` 净荷恰好为 **`240 × 2 × 2 = 960 Bytes`**（单声道麦克风 `10 ms` 亦为 `480 × 1 × 2 = 960 Bytes`），加上 `32 Bytes` 媒体帧头总长 **`992 Bytes`**——严格小于全球所有 IPv4/IPv6/VLAN/Wi-Fi 最小无分片 MTU（`1280 Bytes`），零编码延迟且有线端到端增量延迟仅 **`~20–26 ms`**！

#### 32 字节定长二进制媒体帧头（`AudioUdpFrameHeader`，Big-Endian，缓存行半宽对齐）

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                         Magic "MDA1"                          |  0..3   (0x4D 0x44 0x41 0x31)
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|Ver|D|E|Ch |Cdc|  StreamKind   |         FrameSamples          |  4..7   (v=1, DTX, Enc, Ch, Codec, 240/480)
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       SourceHostShortId                       |  8..11  (uint32_be, 0x40 握手映射)
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                         SequenceNumber                        | 12..15  (uint32_be, 单调递增每包+1)
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
+                      CaptureMonotonicUs                       + 16..23  (uint64_be, 发送端单调时钟微秒)
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
+                           AuthTag64                           + 24..31  (uint64_be, HMAC-SHA256 前64位截断)
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                 Audio Payload (0 / 480 / 960 B)               | 32..N   (PCM16LE 交织样本 或 Opus 帧)
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

- **字段精确位定义**：
  - `Offset 0..3`（`4B`）：固定魔数 `"MDA1"`，首字节快速过滤非音频杂包。
  - `Offset 4`（`1B` `versionFlags`）：
    - `bits [7..6]`：协议版本 `01`（`v1`）；
    - `bit [5]`（`D`）：`isDtxHeartbeat`（`1` = 静音休眠心跳帧，净荷长度 `0 B`）；
    - `bit [4]`（`E`）：`isEncrypted`（默认 `0` 明文局域网内鉴别传输；置 `1` 时启用预留的 AES-128-GCM 加密净荷扩展，Nonce 由 `SourceHostShortId || SequenceNumber || StreamKind` 派生，尾部附 `16B` GCM Tag）；
    - `bits [3..2]`（`Ch`）：声道编码（`01` = 单声道 `1ch` 麦克风流，`10` = 立体声 `2ch` 系统音源流）；
    - `bits [1..0]`（`Cdc`）：编解码格式（`00` = `48 kHz 16-bit Signed Little-Endian Interleaved PCM`，**默认零算法延迟主力格式**；`01` = `Opus 48 kHz` 可选弱网扩展；`10` = `24-bit PCM` 预留）。
  - `Offset 5`（`1B` `streamKind`）：`0x01 = HostSystemAudio`（该主机第 2 栏系统音源），`0x02 = GlobalActiveMic`（该主机采集并经 AEC3 处理后的全局唯一麦克风流）。
  - `Offset 6..7`（`2B` `uint16_be frameSamples`）：每声道样本帧数（有线/常规默认 `240` = `5 ms`；Opus 弱网模式 `480` = `10 ms`）。
  - `Offset 8..11`（`4B` `uint32_be sourceHostShortId`）：发送主机在 `0x40 audioSessionHello` 中派生的 `FNV-1a 32-bit` 非零短标识（省去每 `5 ms` 重复携带 36 字节 UUID 字符串）。
  - `Offset 12..15`（`4B` `uint32_be seq`）：按 `(sourceHostShortId, streamKind)` 独立递增的包序号，用于乱序重排窗口、丢包补偿（PLC）与防重放滑动窗口（窗口宽度 `512` 包）。
  - `Offset 16..23`（`8B` `uint64_be captureMonotonicUs`）：采集完成瞬间的单调微秒时间戳（`mach_continuous_time` / `QueryPerformanceCounter`），用于接收端计算网络抖动（RFC 3550 Interarrival Jitter）。
  - `Offset 24..31`（`8B` `uint64_be authTag64`）：复用双端现成的 `PeerProtocol::HmacSha256` / `CryptoKit.HMAC<SHA256>`（或超快 SipHash-2-4），使用双方在受信任 TCP 控制信道 `0x40` 交换的双向 `128-bit sessionKey` 对 `Header[0..23] || Payload` 计算鉴别标签并取高 64 位，常量时间比对（`ConstantTimeEqual`）通过后才入环形队列，彻底杜绝公共局域网内恶意伪造 UDP 噪音包注入攻击（单包计算开销 `< 0.4 µs`）。

#### 有线与 Wi-Fi 自适应抖动缓冲（Adaptive Jitter Buffer & PLC）

| 链路画像（自动探测 `PeerConnection` `isWiredLink` + 实时 Jitter $J$） | 目标缓冲水位 $L_{\text{target}}$ | 端到端总增量延迟 | 丢包隐藏（PLC）策略 |
| :--- | :--- | :--- | :--- |
| **有线千兆 / 雷电直连 / `169.254` & `fe80::` 链路**（$J < 1.5\text{ ms}$） | **`10 ms`**（2 个 `5 ms` 包） | **`~20–26 ms`**（唇音同步无感级） | 单包丢失做上一帧尾部周期汉宁窗外推衰减 |
| **优质 5GHz / Wi-Fi 6 局域网**（$1.5\text{ ms} \le J < 6\text{ ms}$） | **`20–25 ms`**（4~5 个 `5 ms` 包） | **`~32–42 ms`** | 乱序重排槽 + 连续丢包 1~3 帧俯冲淡出，连续丢包 `> 4` 帧平滑切静音 |
| **拥塞跨路由 Wi-Fi**（$J \ge 6\text{ ms}$） | 动态爬升至 **`35–60 ms`**（空闲静音期回落） | **`~50–75 ms`** | 自动放宽水位上限防破音（可选启用 Opus 带内 FEC 扩展） |

### 6.3 自适应时钟漂移补偿（PI-ASRC）与静音停发（DTX）

#### 6.3.1 消除双机声卡晶振偏差的 PI-ASRC 控制器

发送机声卡标称 `48000.0 Hz` 实际可能是 `48002.4 Hz`（`+50 ppm`），接收机声卡可能是 `47997.6 Hz`（`-50 ppm`）。若不做自适应重采样，每秒会累积 `4.8 samples`（`0.1 ms/s`），每运行约 `100 秒` 就会耗尽或撑爆 `10 ms` 低延迟缓冲区，产生周期性「啪嗒」断流爆音！

接收端为每条入站流配置一套**无锁 SPSC 环形缓冲区水位驱动的 PI 分数重采样器（PI-ASRC）**：
1. **水位低通滤波观测**：每次渲染回调读取当前环形缓冲区可读样本时长 $L(t)$（单位 ms），通过时间常数 $\tau = 2.0\text{ s}$ 的一阶指数滑动平均滤除网络瞬时抖动：
   $$L_{\text{ema}}[k] = (1 - \alpha) L_{\text{ema}}[k-1] + \alpha L[k], \qquad e[k] = L_{\text{ema}}[k] - L_{\text{target}}$$
2. **PI 比例积分比率解算**：计算重采样步长比 $r[k] = \frac{f_{\text{in\_eff}}}{f_{\text{out}}}$（当缓冲区偏满 $e > 0$ 时令 $r > 1.0$ 略微加快消费；偏空 $e < 0$ 时令 $r < 1.0$ 略微放慢消费）：
   $$r[k] = 1.0 + \text{clamp}\!\Bigl(-0.0015,\; +0.0015,\; K_p \cdot e[k] + K_i \sum e[k]\Bigr)$$
   其中 $K_p = 1.5 \times 10^{-5}\text{ ms}^{-1}$，$K_i = 2.0 \times 10^{-7}\text{ ms}^{-1}\text{frame}^{-1}$，且相邻帧斜率限制 $|\Delta r| \le 50\text{ ppm/s}$。
   - **听感无损证明**：最大调节幅度上限 $\pm 1500\text{ ppm} = \pm 0.15\% \approx \pm 2.6\text{ 音分（cents）}$，远低于人类听觉对音高变化的最小可觉差阈值（`5–10 cents`），常规晶振漂移收敛稳态仅在 `±30~120 ppm` 内微幅呼吸，**连续挂机 7×24 小时零爆音、零延迟膨胀**。
3. **4 点三次 Hermite / 16 相位窗函数 Sinc 插值核**：使用 `float32` 累加相位器（`double phase` 防长期浮点精度损失），单立体声 `240` 样本帧重采样耗时 `< 4 µs`。

#### 6.3.2 连续静音停发（DTX，空闲 0 带宽空耗）

```mermaid
sequenceDiagram
    participant Src as 源主机采集线程 (5ms 帧)
    participant Net as UDP 49530 媒体面
    participant Dst as 接收主机 JitterBuffer & ASRC

    Note over Src: 正常播放音乐/说话 (RMS >= -65 dBFS)
    Src->>Net: MDA1 Data (seq=101, D=0, 960B PCM)
    Net->>Dst: 入队 SPSC RingBuffer -> PI-ASRC 渲染

    Note over Src: 音频暂停，连续 100 帧 (500ms) 峰值 <= -65 dBFS
    Src->>Net: 发送 3 帧余弦淡出归零尾包 (seq=201..203, D=0)
    Note over Src,Dst: 进入 DTX_SILENCE 休眠态（停止发送 992B 数据包，带宽降为 0）

    loop 每 1000ms 保活（穿过 NAT / 防火墙状态表）
        Src->>Net: MDA1 Heartbeat (seq=204, D=1, Payload=0B, 仅 32B 头)
        Net->>Dst: 刷新流存活计时器，渲染端输出纯净零静音并冻结 ASRC 积分器
    end

    Note over Src: 新声音突发出现（启用 2ms 预卷缓冲保护起音瞬态！）
    Src->>Net: MDA1 Data (seq=205, D=0, 960B PCM)
    Net->>Dst: 预置目标水位 L_target 零垫帧 + 2ms 淡入无缝恢复播放
```

---

## 7. 双端核心数据结构与 Windows 跨进程 IPC 契约

### 7.1 跨平台核心领域模型（`macos/Sources/Core/Audio/AudioMixerModels.swift` & `windows/AudioMixerProtocol.h`）

所有设备使用跨重启稳定的全局复合主键 **`deviceGlobalId = "<hostId>::<platformEndpointUid>"`**（例如 `"8f14e45f-...::BuiltInSpeakerDevice"` 或 `"3c91a022-...::{0.0.0.00000000}.{guid}"`），绝不使用热插拔易变的裸整数 `AudioDeviceID` 作为跨机同步主键：

```swift
// macos/Sources/Core/Audio/AudioMixerModels.swift (纯 Core 层，零 AppKit/SwiftUI 依赖，100% 受 ./test.sh 覆盖)

public enum AudioEndpointKind: String, Codable, Equatable, Sendable {
    case builtInMic
    case headsetMic          // AirPods / 蓝牙耳机麦 / 有线耳麦
    case externalMic         // USB 电容麦 / 声卡输入
    case builtInSpeaker
    case headphones          // AirPods / 蓝牙头戴 / 3.5mm 耳机 / USB 耳机（触发防社死断连保护！）
    case externalSpeaker     // USB DAC / 桌面音箱
    case displaySpeaker      // HDMI / DP / Thunderbolt 外接屏（自动关联 DDC 0x62 或 Redmi BLE/ADB）

    public var isPersonalHeadphoneOutput: Bool {
        self == .headphones
    }

    public var isLoudspeakerOutput: Bool {
        switch self {
        case .builtInSpeaker, .externalSpeaker, .displaySpeaker: return true
        default: return false
        }
    }
}

public enum OutputGainControlMode: String, Codable, Equatable, Sendable {
    case osEndpointHardware  // CoreAudio VirtualMainVolume / WASAPI IAudioEndpointVolume
    case smartMonitorBleAdb  // Redmi G Pro 27U BLE "VOLUME" / ADB VolDirectTool
    case ddcHardwareVcp62    // DDC/CI VCP 0x62 + 0x8D
    case pureSoftwareDigital // 无硬件音量接口的 HDMI/DP 显示器，全软件数字乘法
}

public struct AudioEndpointDescriptor: Codable, Equatable, Identifiable, Sendable {
    public var id: String { globalId }
    public let globalId: String             // "<hostId>::<platformUid>"
    public let hostId: String               // 36-char lowercase Peer Synergy UUID
    public let hostShortName: String        // "MacBook" / "Windows"
    public let platformUid: String          // CoreAudio DeviceUID / WASAPI Endpoint ID
    public let displayName: String          // "AirPods Pro" / "Redmi 27U"
    public let isInput: Bool
    public let kind: AudioEndpointKind
    public let gainMode: OutputGainControlMode
    public let linkedDisplayKey: String?    // 关联 PeerDisplayDescriptor.displayKey 或 SmartMonitor UUID
    public var isOnline: Bool
    public var isSuspendedByDisconnect: Bool // 耳机防社死断连挂起标记
}

public struct EntityVersionStamp: Codable, Comparable, Equatable, Sendable {
    public var lamportSeq: UInt64
    public var writerHostId: String

    public static func < (lhs: Self, rhs: Self) -> Bool {
        lhs.lamportSeq != rhs.lamportSeq
            ? lhs.lamportSeq < rhs.lamportSeq
            : lhs.writerHostId < rhs.writerHostId
    }
}

public struct VolumeMuteState: Codable, Equatable, Sendable {
    public var volume: Int                  // 0...100
    public var preMuteVolume: Int           // 1...100（单击解除静音恢复值）
    public var muted: Bool
    public var stamp: EntityVersionStamp
}

public struct DistributedAudioMixerState: Codable, Equatable, Sendable {
    public var activeMicGlobalId: String?
    public var activeMicSelectionStamp: EntityVersionStamp
    public var micStates: [String: VolumeMuteState]        // key: mic globalId
    public var micReceivers: [String: Bool]                // key: hostId -> 是否接收收音
    public var micReceiverStamps: [String: EntityVersionStamp]
    public var hostSources: [String: VolumeMuteState]      // key: hostId
    public var outputDevices: [String: VolumeMuteState]    // key: output globalId
}
```

### 7.2 Windows `TrayProtocol.h` 平凡可拷贝（POD）跨进程扩展契约

在 Windows 双进程模型中，`MainWindow.cpp`（运行于 `--ui` 子进程）渲染三栏手风琴需要从 `TrayHost` 守护进程实时接收完整三栏快照，并向 `TrayHost` 发送零竞态操作指令。严格遵守 [`windows/TrayProtocol.h`](../windows/TrayProtocol.h) 的两条现有硬不变量：

1. **`Snapshot` 零堆内存 POD 扩展**（保持 `static_assert(std::is_trivially_copyable_v<TrayProtocol::Snapshot>)`）：
   ```cpp
   // windows/TrayProtocol.h 新增定长 POD 槽位定义
   inline constexpr int MaxAudioMics    = 12;
   inline constexpr int MaxAudioHosts   = 6;
   inline constexpr int MaxAudioOutputs = 16;

   struct AudioMicSlot {
       char globalId[128];
       char hostId[48];
       char name[64];
       char hostShortName[32];
       int  kind;          // AudioEndpointKind
       int  volume;        // 0..100
       bool isActive;      // 全局唯一激活收音主麦
       bool muted;
       bool online;
   };

   struct AudioHostSlot {
       char hostId[48];
       char name[64];
       char shortName[32];
       char osLabel[16];   // "macOS" | "Win 11"
       int  volume;        // 0..100
       bool muted;
       bool receivesActiveMic;
       bool hasVirtualMicSink;
       bool isLocal;
       bool online;
   };

   struct AudioOutputSlot {
       char globalId[128];
       char hostId[48];
       char name[64];
       char hostShortName[32];
       int  kind;          // AudioEndpointKind
       int  gainMode;      // OutputGainControlMode
       int  volume;        // 0..100
       bool muted;
       bool online;
       bool suspendedByDisconnect;
   };

   // 嵌入 TrayProtocol::Snapshot 末尾：
   bool showAudioMixerInPanel;
   bool autoSpeakerAecEnabled;
   bool aecCurrentlyActive;
   int  audioMicCount;
   int  audioHostCount;
   int  audioOutputCount;
   AudioMicSlot    audioMics[MaxAudioMics];
   AudioHostSlot   audioHosts[MaxAudioHosts];
   AudioOutputSlot audioOutputs[MaxAudioOutputs];
   ```
2. **UI → Tray 命令投递防重排竞态设计**：
   - 所有新增标量 `TrayProtocol::Command` 枚举项（如 `ToggleShowAudioMixer`、`SetAutoSpeakerAec`、`ToggleAllAudioHosts`）**必须插入在 `Command::Exit` 之前**，以满足 `TrayHost.cpp:530` 的区间校验 `msg >= UINT(Command::Refresh) && msg <= UINT(Command::Exit)`；
   - 针对具体设备/主机的选麦、开关接收电脑、单击静音与横拖调音，**不传易因热插拔错位的数组下标**，而是新增 `WM_COPYDATA` 通道号 **`AudioMixerCommandId = 4`**，传递按 `globalId / hostId` 寻址的定长 POD 载荷：
     ```cpp
     inline constexpr ULONG_PTR AudioMixerCommandId = 4;

     enum class AudioUiOp : int {
         SelectActiveMic     = 1, // targetId = mic globalId
         ToggleMicMute       = 2, // targetId = mic globalId
         SetMicVolume        = 3, // targetId = mic globalId, value = 0..100, isPreview = drag
         ToggleMicReceiver   = 4, // targetId = receiver hostId
         ToggleHostMute      = 5, // targetId = hostId
         SetHostVolume       = 6, // targetId = hostId, value = 0..100
         ToggleOutputMute    = 7, // targetId = output globalId
         SetOutputVolume     = 8, // targetId = output globalId, value = 0..100
     };

     struct AudioMixerCommandPayload {
         AudioUiOp op;
         int       value;
         bool      isPreview;
         char      targetId[128];
     };
     static_assert(std::is_trivially_copyable_v<AudioMixerCommandPayload>);
     ```

### 7.3 实时音频线程铁律与性能/内存预算

| 指标维度 | 硬性工程预算 | 实现保障手段 |
| :--- | :--- | :--- |
| **实时音频回调零阻塞（RT-Safety）** | CoreAudio `IOProc` 与 WASAPI Event 线程回调内：**`0` 次 `malloc`/`new`、`0` 次互斥锁（`NSLock`/`std::mutex`）、`0` 次 Objective-C 消息派发或磁盘/Socket 阻塞系统调用** | 全部 PCM 缓冲在流启动时一次性预分配对齐内存；UI/网络线程与实时回调之间仅通过 `std::atomic`（`memory_order_acquire/release`）与预分配定长无锁单生产者单消费者环形队列（Lock-Free SPSC Ring Buffer）交换样本与目标增益 |
| **实时线程调度优先级** | 满载编译或 4K 游戏下 `0` 爆音断流 | macOS：UDP 媒体收发线程提升至 `THREAD_TIME_CONSTRAINT_POLICY`（或 `QoS .userInteractive`）；Windows：采集、UDP 接收与渲染工作线程调用 `AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex)`（链接 `avrt.lib`） |
| **托盘空闲驻留内存** | Windows 托盘守护进程空闲 `< 14 MiB`（较现网 `< 10 MiB` 增量 `≤ 4 MiB`）；macOS 增量 `≤ 6 MiB` | `DirectHardwareBypass` 懒初始化策略：无跨机流且无外放 AEC 时不分配环形缓冲与 `MdAec3Handle`（AEC3 实例约 `1.4 MiB` 仅在外放收音期按需驻留，停用 `30s` 后自动释放） |
| **活跃混音 CPU 占用** | 双机双向 `48 kHz` 混音 + PI-ASRC 在 Apple M1/M2 或 Intel i5 上 **`< 1.2%` 单核**；开启 AEC3 时额外 **`< 1.8%` 单核** | `5 ms` 纯 `PCM16` 免编解码开销 + SIMD 向量化混音/重采样 + DTX 静音期自动零包休眠 |

---

## 8. Mission 5 可执行工程拆解蓝图（Multi-Wave 并行编码规范）

### 8.1 双端新增与修改文件全量清单

```text
third_party/webrtc_aec3/
├── LICENSE                                         # [新增] BSD-3-Clause 许可证声明
├── include/
│   ├── midisplay_aec3.h                            # [新增] 纯 C ABI 桥接头文件
│   └── module.modulemap                            # [新增] Swift 模块映射 (module MiDisplayAEC3)
└── src/                                            # [新增] 精简 WebRTC AEC3 C++ 静态源码与 midisplay_aec3.cc
scripts/
└── build-aec3-macos.sh                             # [新增] macOS arm64/x86_64 静态库增量缓存编译脚本

macos/
├── Sources/Core/Audio/
│   ├── SystemAudioOutputMonitor.swift              # [修改] 扩展全量输入/输出设备枚举、耳机分类与硬件音量双向监听
│   ├── AudioMixerModels.swift                      # [新增] 三栏分布式领域模型、级联增益拆分算子、Per-Entity LWW 状态机
│   ├── AudioMediaWireCodec.swift                   # [新增] 32B MDA1 UDP 媒体帧编解码、HMAC Tag64、DTX 检测器
│   ├── AudioDspPipeline.swift                      # [新增] Lock-Free SPSC RingBuffer、PI-ASRC 重采样、LinearGainRamp、SoftLimiter
│   ├── AcousticEchoCanceller.swift                 # [新增] MiDisplayAEC3 Swift 封装、零配置启停控制器与外放参考流合成器
│   ├── CoreAudioProcessTapCapture.swift            # [新增] #available(macOS 14.2,*) ProcessTap + 私有聚合设备采集与 13.0 降级探针
│   ├── CoreAudioDirectedRenderer.swift             # [新增] AUHAL 指定 AudioDeviceID 渲染、AirPods A2DP<->HFP 热重配、虚拟麦注入
│   └── AudioUdpMediaEngine.swift                   # [新增] 双栈 UDP 49530 媒体收发、JitterBuffer 与 PLC
├── Sources/Core/Peer/
│   ├── PeerProtocol.swift                          # [修改] 注册 0x40..0x46 PeerMessageType 与控制面 JSON 报文结构
│   └── MenuBarPanelPlacement.swift                 # [修改] 新增 showAudioMixerInPanel 模块显隐解析
├── Sources/App/
│   ├── AudioMixerCoordinator.swift                 # [新增] @MainActor 协调器：衔接 PeerLink、DDC/BLE 显示器后端、防社死保护与 HUD
│   ├── AudioMixerDeckView.swift                    # [新增] 344pt 三栏手风琴卡片、麦克风滑动让位揭幕双层舞台、零滑轨水位瓷片
│   ├── PanelContent.swift                          # [修改] 挂载 AudioMixerDeckView，当混合器显示时收编单屏卡内旧音量滑块
│   ├── AppState.swift                              # [修改] 接入 AudioMixerCoordinator，键盘音量键统一路由至第 3 栏激活发声设备
│   ├── SettingsView.swift                          # [修改] 退役「智能音频输出路由/音量控制目标」，新增外放 AEC3 开关与虚拟麦状态引导
│   ├── ExternalDisplaySettingsDetailView.swift     # [修改] 退役逐屏「接管键盘音量键」开关
│   └── MenuBarController.swift                     # [修改] 右键模块弹窗新增「音频混合器」显隐开关
└── Tests/
    ├── AudioMixerStateAndGainTests.swift           # [新增] 级联公式、硬件/数字增益防双重衰减、LWW 合并、防社死状态机单测
    └── AudioMediaWireAndDspTests.swift             # [新增] MDA1 32B 帧头、MTU 边界、DTX、PI-ASRC 收敛与 SoftLimiter 单测

windows/
├── AudioMixerProtocol.h                            # [新增] 纯 C++20 跨平台领域模型、0x40..0x46 JSON 编解码、MDA1 帧头（支持 macOS clang++ 单测）
├── AudioDspPipeline.h                              # [新增] 纯 C++20 SPSC RingBuffer、PI-ASRC、GainRamp、SoftLimiter（零 Win32 依赖，可宿主机单测）
├── AudioMixerEngine.h / AudioMixerEngine.cpp       # [新增] WASAPI ProcessLoopback 采集、三级本机闭嘴、IMMDevice 定向渲染、VB-Cable 注入、UDP 49530 & AEC3
├── AudioMixerDeckControl.h / .cpp                  # [新增] WinUI 3 纯代码三栏手风琴控件、滑动让位双层舞台与零滑轨 Scrub 瓷片
├── PeerProtocol.h                                  # [修改] 注册 0x40..0x46 PeerMessageType 枚举
├── TrayProtocol.h                                  # [修改] 扩展 POD Snapshot 三栏槽位与 AudioMixerCommandId=4 WM_COPYDATA 契约
├── TrayHost.cpp                                    # [修改] 分发 AudioMixerCommandId 与新增标量 Command（置于 Command::Exit 之前）
├── AppState.h / AppState.cpp                       # [修改] 托管 AudioMixerEngine、对接 DDC/BLE 显示器后端、统一全局音量键与 Snapshot 投影
├── MainWindow.h / MainWindow.cpp                   # [修改] 挂载 AudioMixerDeckControl 并收编 m_volumeBlock
├── SettingsWindow.h / SettingsWindow.cpp           # [修改] 退役 m_audioRoutingSegment 与逐屏音量键开关，新增 AEC3 开关与 VB-Cable 检测卡
├── Config.h / Config.cpp                           # [修改] 持久化 AudioExpandedColumn、ShowAudioMixerInPanel、AutoSpeakerAec、AudioMuteRecovery
├── MonitorSwitch.vcxproj                           # [修改] 加入新增 .cpp 与 third_party/webrtc_aec3 静态编译项，链接 mmdevapi.lib 与 avrt.lib
└── tests/
    └── AudioMixerTests.cpp                         # [新增] 纯 C++20 宿主机单测（clang++ -std=c++20 与 MSVC 双重编译）

build.sh / test.sh                                  # [修改] 调用 scripts/build-aec3-macos.sh 并在 Info.plist 写入 NSAudioCaptureUsageDescription / NSMicrophoneUsageDescription
```

### 8.2 Mission 5 四波次并行编码编排（同 Wave 写集严格互斥 $W_i \cap W_j = \emptyset$）

Mission 5 Lead 可直接按以下 4 个 Wave 调度 Herdr Worker Tabs，同波次任意两个小兵之间**零共享修改文件**，彻底杜绝合并冲突：

| 波次 | Worker ID 与推荐模型路由 | 严格互斥写集（`write_set`） | 单一可验证闭环与最小验证命令 |
| :--- | :--- | :--- | :--- |
| **Wave 1**<br>协议、DSP 纯逻辑核与 AEC3 静态构建底座 | **`w1-aec3-build`**<br>`L2-W` `Gemini 4 Neon (Medium)` | `third_party/webrtc_aec3/**`, `scripts/build-aec3-macos.sh`, `build.sh`, `test.sh` | 完成 BSD AEC3 静态源码封装、`midisplay_aec3.h` C ABI 与 macOS 双架构增量缓存构建脚本、Info.plist 权限描述。<br>验证：`ARCHS=arm64 ./build.sh && ./test.sh 2>&1 \| tail -n 50` |
| **Wave 1** | **`w1-mac-core-model`**<br>`L2-W` `Gemini 4 Neon (Medium)` | `macos/Sources/Core/Audio/AudioMixerModels.swift`, `macos/Sources/Core/Audio/AudioMediaWireCodec.swift`, `macos/Sources/Core/Audio/AudioDspPipeline.swift`, `macos/Sources/Core/Peer/PeerProtocol.swift`, `macos/Tests/AudioMixerStateAndGainTests.swift`, `macos/Tests/AudioMediaWireAndDspTests.swift` | 完成 macOS 纯 Core 领域模型、级联增益拆分算子、`0x40–0x46` 控制报文、`MDA1` 32B 媒体编解码、PI-ASRC / SoftLimiter / DTX 及全套 Swift 单测。<br>验证：`./test.sh 2>&1 \| tail -n 50` |
| **Wave 1** | **`w1-win-core-model`**<br>`L2-W` `Gemini 4 Neon (Medium)` | `windows/AudioMixerProtocol.h`, `windows/AudioDspPipeline.h`, `windows/PeerProtocol.h`, `windows/TrayProtocol.h`, `windows/tests/AudioMixerTests.cpp` | 完成与 macOS 字节级互通的 C++20 协议/模型头、POD `Snapshot` & `AudioMixerCommandPayload` 静态断言、C++20 PI-ASRC/DSP 与宿主机单测。<br>验证：`clang++ -std=c++20 -Wall -Wextra -Werror -Iwindows windows/tests/AudioMixerTests.cpp -o /tmp/win_audio_tests && /tmp/win_audio_tests && clang++ -std=c++20 -Iwindows windows/tests/PeerTests.cpp -o /tmp/win_peer_tests && /tmp/win_peer_tests 2>&1 \| tail -n 50` |
| **Wave 2**<br>双端底层音频采集、渲染、UDP 媒体与 AEC3 管线 | **`w2-mac-audio-engine`**<br>`L3-W` `Gemini 4 Neon (High)`（或绿区 `Claude Sonnet 5.5 (High)`） | `macos/Sources/Core/Audio/SystemAudioOutputMonitor.swift`, `macos/Sources/Core/Audio/AcousticEchoCanceller.swift`, `macos/Sources/Core/Audio/CoreAudioProcessTapCapture.swift`, `macos/Sources/Core/Audio/CoreAudioDirectedRenderer.swift`, `macos/Sources/Core/Audio/AudioUdpMediaEngine.swift` | 完成 macOS 14.2+ `ProcessTap`（含 `.mutedWhenTapped` 与 13.0 降级）、`AUHAL` 定向渲染与 AirPods 热重配、虚拟麦写入、UDP `49530` 收发及 `MiDisplayAEC3` 管线。<br>验证：`./test.sh && ARCHS=arm64 ./build.sh 2>&1 \| tail -n 50` |
| **Wave 2** | **`w2-win-audio-engine`**<br>`L3-W` `Gemini 4 Neon (High)` | `windows/AudioMixerEngine.h`, `windows/AudioMixerEngine.cpp`, `windows/Config.h`, `windows/Config.cpp`, `windows/MonitorSwitch.vcxproj` | 完成 Windows `PROCESS_LOOPBACK` 排除自身采集、三级本机闭嘴与崩溃恢复日志、WASAPI Shared Mode 定向渲染、`VB-Cable` 自动注入、MMCSS `Pro Audio` 线程、UDP `49530` 与 AEC3 串联及 `.vcxproj` 配置（含非 `_WIN32` 宿主机编译桩）。<br>验证：`clang++ -std=c++20 -Iwindows -Ithird_party/webrtc_aec3/include -fsyntax-only windows/AudioMixerEngine.h && clang++ -std=c++20 -Iwindows windows/tests/AudioMixerTests.cpp -o /tmp/win_audio_tests && /tmp/win_audio_tests 2>&1 \| tail -n 50` |
| **Wave 3**<br>三栏手风琴 UI、统一音量键与旧版收编 | **`w3-mac-ui-integration`**<br>`L2-W` `Gemini 4 Neon (Medium)` | `macos/Sources/Core/MenuBarPanelPlacement.swift`, `macos/Sources/App/AudioMixerCoordinator.swift`, `macos/Sources/App/AudioMixerDeckView.swift`, `macos/Sources/App/PanelContent.swift`, `macos/Sources/App/AppState.swift`, `macos/Sources/App/SettingsView.swift`, `macos/Sources/App/ExternalDisplaySettingsDetailView.swift`, `macos/Sources/App/MenuBarController.swift` | 完成 macOS `344pt` 三栏手风琴、麦克风滑动让位露出 2 列电脑网格、零滑轨水位瓷片、DDC/BLE 显示器后端接驳、防社死挂起、统一键盘音量键 HUD 与旧路由设置退役。<br>验证：`./test.sh && ./build.sh && codesign --verify --deep --strict build/MiDisplay.app 2>&1 \| tail -n 50` |
| **Wave 3** | **`w3-win-ui-integration`**<br>`L2-W` `Gemini 4 Neon (Medium)` | `windows/AudioMixerDeckControl.h`, `windows/AudioMixerDeckControl.cpp`, `windows/TrayHost.cpp`, `windows/AppState.h`, `windows/AppState.cpp`, `windows/MainWindow.h`, `windows/MainWindow.cpp`, `windows/SettingsWindow.h`, `windows/SettingsWindow.cpp` | 完成 WinUI 3 纯代码三栏手风琴与滑动让位双层舞台、`TrayHost` `AudioMixerCommandId=4` 分发、`AppState` 协调与旧路由设置退役。<br>验证：跑通 `windows/tests/*.cpp` 全量 12 套宿主机 C++20 单测回归 |
| **Wave 4**<br>异构架构终审 | **`w4-arch-review`**<br>`L4-W` 只读 `--mode plan`（绿/黄区 `Claude Opus 5.5 (Medium)` / 红区 `Gemini 4 Carbon (Medium)`） | 只读（`no_worktree: true` detached 快照） | 逐项核查双端 `0x40–0x46` JSON 字段大小写一致性、`MDA1` 字节序、RT 回调无锁无分配、签名 DR 无 `cdhash`、`Command::Exit` 枚举边界及 `DESIGN.md` 零蓝色合规性 |

### 8.3 纯逻辑单元测试覆盖矩阵

所有新增算法与协议必须在无真实声卡硬件的 CI / 宿主机环境下 `100%` 可确定性回归（macOS 通过 `./test.sh` 自动发现 `func run*Tests()`，Windows 通过 `clang++ -std=c++20 -Iwindows` 及 `VolumeTests.vcxproj`）：

1. **乘法级联与硬件/数字增益防双重衰减单测**：
   - 验证 `Vol(Win)=80%, Vol(AirPods)=20%` 时，`effectiveAcousticPercent == 16%`；且当 `gainMode != .pureSoftwareDigital` 时，`hardwareTargetPercent == 20%`、`digitalStreamMultiplier == 0.80f`（绝非 `0.16f`）；当 `gainMode == .pureSoftwareDigital` 时，`digitalStreamMultiplier == 0.16f`。
2. **三栏手势与单选互斥状态机单测**：
   - 验证 `|dx| = 4.2 < 5` 触发静音翻转并恢复 `preMuteVolume`；`|dx| = 42` 按 `0.85 * tileWidth` 连续映射 `[0, 100]`；
   - 验证选中新麦克风时旧麦克风自动释放、`micRevealed` 置 `true`、原 `0%` 音量自动回弹 `70%`。
3. **Per-Entity LWW 并发合并幂等性单测**：
   - 模拟 Mac 与 Win 同时拖动不同瓷片及同一瓷片，验证 `(lamportSeq, writerHostId)` 在任意消息乱序到达下最终收敛一致。
4. **防社死耳机断连状态机单测**：
   - 模拟 `headphones` 设备离线事件，断言该输出立即转入 `muted = true && isSuspendedByDisconnect = true`，断言 `builtInSpeaker` 保持 `muted = true`，且当激活输出数归零时本机闭嘴标志置 `true`。
5. **`MDA1` 32B 媒体帧与双端跨语言字节向量单测**：
   - 固定一组黄金测试向量（Golden Hex Vector）同时写入 `AudioMediaWireAndDspTests.swift` 与 `windows/tests/AudioMixerTests.cpp`，断言 Swift 编码的 `32B Header + AuthTag64 + PCM16LE` 与 C++20 解码结果逐字节 `100%` 一致，且立体声 `5 ms` 包总长恒为 `992 Bytes < 1280 Bytes`。
6. **PI-ASRC 晶振频偏收敛与 Soft Limiter 防削波单测**：
   - 注入 `+100 ppm` 与 `-100 ppm` 合成正弦流持续模拟 `600 秒`，断言环形缓冲水位稳态误差 `< 1.5 ms`、零欠载/溢出、THD+N 失真 `< -75 dB`；
   - 注入两路满幅 `1.0f` 同相正弦叠加（峰值 `2.0f`），断言经 `SoftLimiter` 后所有样本绝对值 `<= 0.989f` 且无导数阶跃跳变。
7. **AEC3 智能启停决策矩阵单测**：
   - 遍历 `{无麦, 闭麦, 开麦}` × `{无输出, 仅 AirPods, AirPods + Redmi 27U, 仅 Mac 扬声器}` × `{设置开, 设置关}` 全 24 种组合，断言 `Aec3Active` 布尔真值表零偏差。

### 8.4 双机真机声学与交互终局验收清单（Definition of Done）

- [ ] **UI 还原与动画验收**：在 macOS 与 Windows 点击托盘图标，三栏手风琴在 `376` pt/DIP 面板内无横向溢出；闭合栏精确维持单图标窄柱（`56` pt/DIP）；在首栏点击切换麦克风时，主麦停驻顶部、其余麦克风丝滑下滑露出底边 `30` pt `"其他 K 个麦克风 ▴"` 把手，下层 2 列电脑网格清晰揭幕并支持多选开关收音；深浅色模式无任何蓝色与 Emoji。
- [ ] **零滑轨手势与级联音量验收**：单击任一瓷片瞬时静音/取消静音，横拖实时改变液态水位；将 `Win 音源` 拖至 `80%`、`Mac AirPods` 拖至 `20%`，AirPods 系统音量精确停在 `20%`，听感与电平表实测 `Win` 播放强度为 `16%`；拨动 AirPods 耳机柄，第 3 栏瓷片百分比实时反向跳动。
- [ ] **统一音量键与旧版收编验收**：在 Windows 键盘或 Mac 键盘按音量加/减/静音，双端第 3 栏开启的发声设备同步增减并弹出 Liquid Glass `VolumeHUD`，第 2 栏各电脑音源比例保持不变；`Redmi G Pro 27U`（BLE/ADB）与普通 DDC 显示器（`VCP 0x62`）在第 3 栏控音顺畅；旧设置页「智能音频输出路由」已干净移除。
- [ ] **本机彻底闭嘴与零回环啸叫验收**：开启 `Mac + Win` 双音源，第 3 栏仅点亮 `Mac AirPods`（关闭所有扬声器），在 Windows 上播放 4K 视频，声音仅在 Mac AirPods 内清晰响起（有线延迟无唇音脱节），Windows 本机扬声器彻底无声，且连续播放 1 小时无任何晶振漂移爆音或双向混音回环啸叫。
- [ ] **防社死断连验收**：双机声音正在通过蓝牙耳机播放时，直接将蓝牙耳机放入充电盒断连，音频流在毫秒级内挂起静音，Mac 与 Windows 的内置扬声器均保持绝对安静。
- [ ] **外放 AEC3 回声消除验收**：第 1 栏选定 `MacBook 内置麦` 并送往 `Windows (VB-Cable)`，第 3 栏开启 `桌面音响 / Redmi 27U` 外放音乐或对方语音，Windows 端录音/会议软件内可清晰听到人声，且外放音乐/对方语音不产生回声串音。
- [ ] **签名与覆盖升级验收**：macOS `codesign --verify --deep --strict build/MiDisplay.app` 通过且 `codesign -dr - build/MiDisplay.app` 不含 `cdhash`；`./install.sh` 覆盖升级后原有辅助功能与系统音频权限无需重新勾选。
