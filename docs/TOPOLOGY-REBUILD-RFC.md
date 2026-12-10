# RFC：Apple Silicon (M2 Pro) 双 4K 显示拓扑按序软件重建技术调研与取证报告

- **状态**：实验调研 RFC（仅保留于本地实验分支 `exp/display-topology-rebuild`，尚未并入正式业务代码）
- **目标硬件**：MacBook Pro（Apple M2 Pro，内置 Liquid Retina XDR ProMotion 屏）+ 双台 Redmi G Pro 27U
  - 2025 款：`XMI27B3` / `MiTV-MFFU1`（HyperOS 2，最高 4K 160Hz，日常 4K 120Hz）
  - 2026 款：`XMI3009`（HyperOS 3，最高 4K 144Hz，日常 4K 120Hz）
- **配套安全取证脚本**：[`macos/tools/probe_hpd_topology.sh`](../macos/tools/probe_hpd_topology.sh)
- **前置约束**：本文所有结论均基于本仓库源码与内置 `Assets/MtkDirectTool.jar` 的静态只读字节码核验，未在夜间向真实显示器写入任何寄存器或修改本机显示拓扑；实机 HPD 脉冲验证留待白天连接 `1 HDMI + 1 DP` 后按第 4 节实验手册执行。

---

## 0. 背景痛点与核心工程目标

### 0.1 真实故障现象

在 Apple M2 Pro MacBook Pro 上同时连接两台 Redmi G Pro 27U（日常均运行于 4K 120Hz，外加一台日常软关闭以降低 GPU 与统一内存合成开销的 MacBook 内置 ProMotion 屏）时，每当 Mac **冷启动或休眠唤醒重建显示拓扑**，高频出现以下故障：

1. M2 Pro 的显示引擎上限为 **2 台外接显示器 + 1 台内置屏**，全部端口共享 Apple Silicon **DCP（Display Coprocessor）** 链路训练状态机与物理带宽/时钟源分配。
2. 当两台高带宽 4K 外接屏并发执行物理链路训练（Link Training）时，其中一台常训练失败或被抢占超时，表现为：
   - 显示器端提示 **「无信号」**；
   - macOS「系统设置 → 显示器」中**根本不存在这台显示器**；
   - CoreGraphics `CGGetOnlineDisplayList` 与私有 `CGSGetDisplayList` 中**均缺失其 `CGDirectDisplayID`**。

### 0.2 已实测的物理恢复规律

实机反复验证确认了稳定的物理规律：

- 当 1 台接 **HDMI**（MacBook 原生 HDMI 2.1 接口）、1 台接 **DP**（USB-C / Thunderbolt 转 DP）时，两条物理总线在 Mac 上完成握手建立拓扑的速度存在显著差异（HDMI 建链通常更快）。
- **100% 稳定恢复手法**：拔掉两台显示器信号线，保持两台显示器处于亮屏待机态 → 先插入第 1 台 → 间隔约 **2.5 秒** → 立即插入第 2 台。Mac 即可稳定完成完整三屏枚举（随后可将内置屏保持软关闭，仅留双 4K 工作）。

### 0.3 核心工程价值

若能利用 `MiDisplay` 已具备的 **蓝牙（BLE）断网通道** 与 **无线 ADB 通道**（二者均为独立于视频信号链路的 **带外控制通道 / Out-of-Band Control Plane**），从显示器端软件按序触发物理层 **HPD（Hot-Plug Detect）重握手**：

1. **零物理插拔**：彻底消除频繁插拔导致的 MacBook 雷电口 / HDMI 口与线材机械磨损；
2. **释放 1 个宝贵的雷电（Thunderbolt / USB-C）接口**：允许用户将其中一台 Redmi G Pro 27U 稳定迁回 MacBook Pro 自带的原生 HDMI 接口，不再为了规避并发竞态而被迫占用两个雷电口；
3. **无感闭环恢复**：配合 `MiDisplay` 现有的 `SystemDisplayManager` 与 `DisplayIdentityMapper`，可在双 4K 拓扑稳定后自动恢复「内置屏软关闭」与「左右屏绑定映射」。

---

## 1. 为什么纯 macOS 端用户态 API 无法单独解决「未枚举屏幕」的顺序握手

### 1.1 Apple Silicon DCP 架构下的显示生命周期分层

在 Apple Silicon（M1/M2/M3/M4）平台上，物理显示接口的底层握手并不由运行 macOS 用户态的 `WindowServer` 或 `SkyLight` 直接驱动，而是由独立的实时协处理器 **DCP（Display Coprocessor，对应驱动 `AppleDCP` / `IOMobileFramebuffer` / `AppleCLCD2`）** 托管，其状态流转严格分为三层：

```text
[物理层 / 线材与 Sink]
  显示器拉高 HPD (+3.3V/+5V)
        │
        ▼
[固件与内核层 / Apple Silicon DCP]
  捕获 HPD 中断 → 读取 DPCD (AUX) / EDID (DDC I2C) → 协商速率/通道数/DSC (Link Training)
  → 仅当训练成功后，向 IOMobileFramebuffer 注册活动 Framebuffer 并上报在线事件
        │
        ▼
[用户态合成层 / WindowServer → SkyLight → CoreGraphics]
  为已上报的 Framebuffer 分配 CGDirectDisplayID
  → 暴露给 CGGetOnlineDisplayList / CGSGetDisplayList / CGSConfigureDisplayEnabled
```

**关键瓶颈**：一旦某台外接屏在 **DCP 物理层 Link Training 阶段失败**，DCP 根本不会向 `IOMobileFramebuffer` 与 `WindowServer` 注册该端口的显示节点，因此用户态不仅拿不到 `CGDirectDisplayID`，甚至无法感知物理线缆已经插在该端口上。

### 1.2 本仓库 `DisplayPower.swift` 能力边界源码核验

核查 [`macos/Sources/Core/DisplayPower.swift`](../macos/Sources/Core/DisplayPower.swift) 与 [`macos/Sources/App/AppState.swift`](../macos/Sources/App/AppState.swift) 中的全部 CoreGraphics / SkyLight 调用：

| 符号 / 类 | 源码位置 | 实际底层能力 | 对「未枚举屏幕」是否有效 |
|---|---|---|---|
| `CGSConfigureDisplayEnabled` / `SLSConfigureDisplayEnabled` | `DisplayPower.swift:462-466, 509-515, 639-664` | 需传入合法的 `CGDirectDisplayID`，在 `CGBeginDisplayConfiguration` → `CGCompleteDisplayConfiguration(..., .forSession)` 事务中软启用或软禁用该屏幕 | **❌ 无效**：无法对不存在于在线列表、没有 `CGDirectDisplayID` 的端口生效；但**✅ 极适合收尾阶段**在双 4K 稳定后软关闭 `CGDisplayIsBuiltin(id) != 0` 的内置屏释放显存 |
| `CGSGetDisplayList` / `SLSGetDisplayList` | `DisplayPower.swift:468-472, 517-522, 551-559` | 相比 `CGGetOnlineDisplayList` 可多拿到已软关闭或合盖状态的已知屏幕 ID | **❌ 无效**：只能看到已被 DCP 成功枚举过的屏幕，Link Training 失败的屏幕同样缺席 |
| `CGGetOnlineDisplayList` / `CGDisplayIsActive` / `CGDisplayIsOnline` | `DisplayPower.swift:562-585` | 只读查询当前已完成物理枚举的在线/活跃屏幕集合 | **🔍 观测核心**：可用于闭环检测「第 1 台是否已枚举就绪」「第 2 台是否上线」 |
| `CGDisplayRegisterReconfigurationCallback` | `AppState.swift:360-368` | 订阅系统显示拓扑变更回调（过滤 `.beginConfigurationFlag` 后触发刷新） | **🔍 观测核心**：事件驱动感知热插拔完成，无需盲等 |
| `DisplayBlankingTransfer`（`CGSetDisplayTransferByFormula/Table`） | `DisplayPower.swift:807-961` | 仅修改已在线屏幕的 RGB Gamma LUT 曲线实现「纯黑熄屏不断链」 | **❌ 无关**：设计目标明确为绝不触碰链路拓扑 |
| `SystemDisplayManager.trackedDisabledIds`（Key: `MonitorSwitch.softDisabledDisplayIds`） | `DisplayPower.swift:488-504` | 持久化记录被 `MiDisplay` 软关闭的屏幕 ID（如内置屏） | **✅ 状态依据**：重建拓扑后可据此判断用户原本是否软关闭了内置屏 |

### 1.3 为什么纯 macOS 侧变通方案（如 `pmset displaysleepnow`）均不成立

1. **用户态无单端口 HPD 复位接口**：macOS 在 Apple Silicon 上未向用户态提供可针对指定物理端口（如 HDMI 端口或某个 Thunderbolt 控制器口）单独拉低/重训 PHY 的公开或常规私有 API；即便通过 IOKit 查找 `AppleDCPAVService` / `AppleCLCD2`，也受限于 SIP / Entitlements 与未公开私有接口，且跨 macOS 小版本极易失效或引发内核 Panic。
2. **`pmset displaysleepnow` 会复现同一竞态**：令主机全部显示管线休眠再唤醒，会导致 DCP 再次对 **全部已插线端口同时发起并发链路训练**，无法制造「第 1 台先稳住、间隔 2.5 秒再让第 2 台介入」的时序隔离，而且还会无故黑掉当前已经正常点亮的那台外接屏。
3. **结论**：**真正的解必须来自带外控制通道（BLE / ADB），由显示器端（Sink）主动按序发起物理 HPD 重握手。**

---

## 2. 带外（Out-of-Band）触发显示器端物理 HPD 重握手的 4 条候选技术路径取证与对比

### 2.1 `Assets/MtkDirectTool.jar` 静态只读字节码取证（关键实证）

为确保本 RFC 与配套实测脚本的所有寄存器命令、CLI 子命令及 TCP Daemon 协议 100% 贴合仓库现网版本，我们对 [`Assets/MtkDirectTool.jar`](../Assets/MtkDirectTool.jar) 进行了只读 DEX 字节码解析（未启动任何外部设备）：

- **文件指纹**：
  - `Assets/MtkDirectTool.jar`：`26,512 bytes`，SHA-256：`b5796bfacf6dfeb1aed2a0680f860946fa5e85a9322f703a70646c0b88947541`
  - 内含 `classes.dex`：`53,728 bytes`，DEX 038（D8 `8.6.2-dev`，`min-api=26`），内置版本标识：**`MtkDirectTool v2.2`**。
- **底层 JNI 反射入口（`MtkDirectTool.ensureTvNative`）**：
  - 经 `PathClassLoader` 加载 `/system/framework/mitvmiddlewareimpl.jar:/system_ext/priv-app/TvServices/TvServices.apk` 与原生库路径 `/vendor/lib64:/system/lib64:/system_ext/lib64`；
  - 反射获取 `com.mediatek.twoworlds.tv.TVNative` 的 3 个核心方法：
    1. `getConfigValue_native(String key, int defaultOrChannel)`（传入 `-1`）
    2. `setConfigValue_native(String key, int value, int isUpdate, int defaultOrChannel)`（传入 `-1`）
    3. `getMinMaxConfigValue_native(String key, int which)`（`0` 取 `min`，`1` 取 `max`）
  - **关键确认 #1（无键名白名单限制）**：`getJniValue` / `setJniValue` / `getMinMax` 均**不拦截键名**，可直接对任意 MTK Config Key 进行读写与范围探测。
- **关键确认 #2（四个目标键已真实存在于 `MtkTvWatchBridge` 官方监听列表）**：
  - 反查 `LMtkTvWatchBridge.<clinit>` 静态初始化数组，显式包含以下 4 个与 HPD / EDID / VRR 直接相关的 MTK 寄存器键名：
    - `g_fusion_picture__dp_edid_version`
    - `g_fusion_picture__hdmi_edid_version`
    - `g_video__dp_adaptive_sync`
    - `g_video__freesync_switch`
  - 此外 `LMtkDirectTool.<clinit>` 还将 `g_video__freesync_switch`、`g_video__dp_adaptive_sync`、`g_video__picture_mode`、`g_disp__disp_back_light`、`g_video__vid_local_dimming` 纳入默认差异监听列表，证实这些键在 Redmi G Pro 27U（2025/2026 款）固件上均为真实可用的原生配置项。
- **关键纠偏 #3（CLI 子命令准确字面量——`getMinMax` 而非 `range`）**：
  - `MtkDirectTool.main` 中的 `Usage` 字符串与分支分发为：
    ```text
    Usage: MtkDirectTool <get/set/ramp/batchGet/getMinMax/setColorGains/setHdrToneMapping/setSoundOutput/getSoundOutput/led/daemon/dump> [args]
    ```
    （外加分支中实际支持的 `setSource <sourceId>`）。
  - 常用 CLI 调用与真实输出/结果文件对照如下：

| CLI 子命令 | 准确调用参数 | Logcat 输出格式（Tag: `MtkDirectTool`） | 结果落盘文件 |
|---|---|---|---|
| 单键读取 | `MtkDirectTool get <key>` | `RESULT: GET <key> = <val>` | `/data/data/mitv.service/cache/.jni_result`（内容 `<val>`） |
| 范围读取 | `MtkDirectTool getMinMax <key>` (**注意非 `range`**) | `RESULT: RANGE <key> = [<min>, <max>]` | `/data/data/mitv.service/cache/.jni_result`（内容 `<min>,<max>`） |
| 批量读取 | `MtkDirectTool batchGet <k1> [k2 ...]` | `RESULT: BATCH_GET keys=...` | `/sdcard/Download/Mimonitor_Toolbox/.mtk_batch_result.txt`（每行 `k=v`） |
| 单键写入 | `MtkDirectTool set <key> <val> [isUpdate]`（建议显式传 `3`） | `RESULT: SET <key> to <val> (isUpdate=<u>), return: <ret>` | `/data/data/mitv.service/cache/.jni_result`（内容 `<ret>`） |
| 切换输入源 | `MtkDirectTool setSource <sourceId>`（校验 `sourceId > 0`） | `RESULT: SET_SOURCE sourceId=<id>` | `/sdcard/Download/Mimonitor_Toolbox/.mtk_source_result.txt` |
| 启动守护进程 | `MtkDirectTool daemon [port]`（默认 `27891`） | `DAEMON_READY port=<p> pid=<pid> uid=<uid>` | 监听 `127.0.0.1:<port>` |

- **关键纠偏 #4（TCP Daemon `127.0.0.1:27891` 真实指令集——读用 `QUERY`、写用 `BATCH`，内置 `SLEEP`）**：
  - 核查 `MtkDirectTool.runDaemon`、`handleQuery`、`handleBatch`，TCP 守护进程支持的顶层命令只有 5 条：`PING`、`QUIT`、`QUERY`、`BATCH`、`SUBSCRIBE`。
  - **不存在 `JNI_GET` 独立操作码**：通过守护进程读取 JNI 寄存器与 `Settings.Global`，必须使用 **`QUERY` 块**：
    ```text
    QUERY
    JNI g_fusion_picture__dp_edid_version g_fusion_picture__hdmi_edid_version g_video__dp_adaptive_sync g_video__freesync_switch
    SETTINGS mitv.tvplayer.hdmi.last.source picture_mode picture_backlight picture_local_dimming
    END
    ```
    守护进程同步返回：
    ```text
    OK
    J g_fusion_picture__dp_edid_version=<val>
    ...
    S picture_mode=<val>
    ...
    ELAPSED <ms>
    END
    ```
  - 写入操作使用 **`BATCH` 块**（支持 `JNI_SET <key> <val> [isUpdate]`、`PUT <key>=<val>`、`REFRESH_PQ`、`SLEEP <ms>`、`SET_SOURCE <id>`、`VOL_SET`、`VOL_MUTE`、`KEY <keycode>` 等）。
  - **极具价值的发现**：`handleBatch` 原生实现了 **`SLEEP <ms>`**（经 `Math.max(0, Math.min(5000, ms))` 限幅在 `0..5000ms`）。这意味着无需多轮 IPC，单次 TCP `BATCH` 即可在显示器本地原子执行完整的「翻转 → `REFRESH_PQ` → `SLEEP 800` → 写回原值 → `REFRESH_PQ`」脉冲序列！
  - **需注意的现有代码限制**：[`android/src/com/monitorswitch/ble/MonitorController.java:56`](../android/src/com/monitorswitch/ble/MonitorController.java#L56) 当前将 `DAEMON_READ_TIMEOUT_MS` 设为 `600ms`。若在 `BATCH` 中使用 `SLEEP 800`，必须为脉冲专用方法传入更长的 `soTimeout`（例如 `sleepMs + 1500ms`），而该耗时仍远低于 macOS [`BleClient.swift:569`](../macos/Sources/Core/BleClient.swift#L569) 的 `5 秒` BLE 单指令超时上限。

---

### 2.2 候选路径 A：端口 EDID 版本寄存器无损翻转脉冲（🥇 首选推荐）

#### 控制命令与执行原语
- **DP / USB-C 端口（`source = 29` 或 `30`）**：目标寄存器 `g_fusion_picture__dp_edid_version`
- **HDMI 端口（`source = 23` 或 `24`）**：目标寄存器 `g_fusion_picture__hdmi_edid_version`
- **通过 ADB + `TvService` 调用（与 `Adb.swift:353-356` `${IFS}` 约定完全一致）**：
  ```sh
  # 1. 只读探测原值 V 与合法范围 [min, max]
  service call TvService 3 s16 "sh -c eval\${IFS}CLASSPATH=/data/data/mitv.service/cache/MtkDirectTool.jar\${IFS}/system/bin/app_process\${IFS}/data/data/mitv.service/cache\${IFS}MtkDirectTool\${IFS}get\${IFS}g_fusion_picture__dp_edid_version"
  service call TvService 3 s16 "sh -c eval\${IFS}CLASSPATH=/data/data/mitv.service/cache/MtkDirectTool.jar\${IFS}/system/bin/app_process\${IFS}/data/data/mitv.service/cache\${IFS}MtkDirectTool\${IFS}getMinMax\${IFS}g_fusion_picture__dp_edid_version"

  # 2. 翻转至相邻合法枚举值 V_alt（例如 V != min ? min : max，或 V+1 / V-1）并刷新画质管线
  service call TvService 3 s16 "sh -c eval\${IFS}CLASSPATH=/data/data/mitv.service/cache/MtkDirectTool.jar\${IFS}/system/bin/app_process\${IFS}/data/data/mitv.service/cache\${IFS}MtkDirectTool\${IFS}set\${IFS}g_fusion_picture__dp_edid_version\${IFS}<V_alt>\${IFS}3"
  am broadcast -a com.xiaomi.mitv.action.PIC_MODE_CHANGED --ei picmode 7

  # 3. 保持 600~1000ms（默认 800ms），确保 Sink 完成 HPD 低电平脉冲（规范要求 >=100ms，留足固件去抖余量）
  sleep 0.8

  # 4. 写回原值 V 并刷新，令 Sink 拉高 HPD 通知 Mac DCP 重读 EDID 并发起全新 Link Training
  service call TvService 3 s16 "sh -c eval\${IFS}CLASSPATH=/data/data/mitv.service/cache/MtkDirectTool.jar\${IFS}/system/bin/app_process\${IFS}/data/data/mitv.service/cache\${IFS}MtkDirectTool\${IFS}set\${IFS}g_fusion_picture__dp_edid_version\${IFS}<V>\${IFS}3"
  am broadcast -a com.xiaomi.mitv.action.PIC_MODE_CHANGED --ei picmode 7
  ```
- **通过 `MtkDirectTool v2.2` 本地 TCP Daemon（`127.0.0.1:27891`）原子执行**：
  ```text
  BATCH
  JNI_SET g_fusion_picture__dp_edid_version <V_alt> 3
  REFRESH_PQ
  SLEEP 800
  JNI_SET g_fusion_picture__dp_edid_version <V> 3
  REFRESH_PQ
  END
  ```

#### 预期物理层 HPD 行为
- 根据 HDMI 2.0/2.1 与 DisplayPort 1.4 规范，当 Sink 切换对外宣告的 EDID 版本表（如 HDMI 2.1 ↔ 2.0 / DP 1.4 ↔ 1.2，对应 Redmi G Pro 27U 固件中携带不同带宽/高刷/FreeSync 能力块的 EDID 矩阵）时，Sink **必须**拉低 HPD 至少 `100ms` 再拉高，强制 Source（Apple Silicon DCP）重新读取 EDID 与 DPCD 能力寄存器并重新执行完整 Link Training。
- 这是所有软件路径中**最贴近物理插拔 HPD 电气语义**的机制。

#### 兼容性与副作用评估
- **现有组件兼容性**：`Assets/MtkDirectTool.jar` 已 100% 原生支持（CLI 与 Daemon `QUERY`/`BATCH` 均直接支持）；`TvServiceBridge.java` 白名单已包含 `/system/bin/app_process` 与 `am`，无需改动特权边界；仅需在 `BleControlService` / `BleProtocol` 新增白名单化指令即可支持蓝牙断网触发。
- **副作用**：极低。由于在 `800ms` 内立即恢复原值 `V`，用户最终的带宽/色深/刷新率能力与操作前完全一致；唯一需在明天实测验证的是：**当该端口当前处于「无信号」状态，或该端口并非当前激活输入源时，修改对应端口的 EDID 版本寄存器是否仍会拉动该物理端口的 HPD 引脚**。

---

### 2.3 候选路径 B：Adaptive-Sync / FreeSync 硬件寄存器脉冲翻转（🥈 强力备选）

#### 控制命令与执行原语
- **DP / USB-C 端口**：`g_video__dp_adaptive_sync`（典型枚举 `0 ↔ 1`）+ `REFRESH_PQ`
- **HDMI 端口**：`g_video__freesync_switch`（典型枚举 `0 ↔ 3`，注意在小米 MTK 固件中该键与 `g_fusion_picture__hdmi_edid_version` 存在联动，开启/关闭 FreeSync 会改写 HDMI EDID 中的 AMD FreeSync VSDB 块）+ `REFRESH_PQ`
- 执行序列与路径 A 同构：先读原值 `V` 与合法范围 `[min, max]` → 翻转至 `V_alt` + `REFRESH_PQ` → 延时 `800ms` → 写回 `V` + `REFRESH_PQ`。

#### 预期物理层 HPD 行为
- VRR / Adaptive-Sync / FreeSync 开关变更直接影响 EDID 中的 VRR 能力描述符（HDMI Forum VRR / AMD FreeSync VSDB 或 DP MSA_TIMING_PAR_IGNORE_EN 能力位），MTK TV 中间件在收到变更后通常会触发该通道的 EDID 重载与 HPD 重脉冲。

#### 兼容性与副作用评估（⚠️ 重点防护）
- **现有组件兼容性**：`Assets/MtkDirectTool.jar` 100% 原生支持，且两个键同时位于 `MtkDirectTool.<clinit>` 和 `MtkTvWatchBridge.<clinit>` 中。
- **高风险副作用（必须做快照还原）**：在 Redmi G Pro 27U 固件上，翻转 FreeSync / Adaptive-Sync **常触发固件联动将 `picture_mode` 自动切至游戏模式**（对应 [`Device.swift:116,143`](../macos/Sources/Core/Device.swift#L116) 中的 SDR `10` / HDR `16`），而切换画面模式又会加载该模式槽位下独立的背光与 MiniLED 控光档位。
- **强制防护措施**：执行路径 B 前**必须快照备份三元组** `(picture_mode, picture_backlight, picture_local_dimming)`（对应 `Settings.Global` 及 `g_disp__disp_back_light` / `g_video__vid_local_dimming`），在写回原 VRR 值并等待约 `300~500ms` 后，校验当前 `picture_mode` 是否发生漂移；若漂移则按原 `rawValue` 还原 `settings put global picture_mode <orig>`，并按需校验恢复背光与控光档位。

---

### 2.4 候选路径 C：物理输入源错峰回避（`EXTSRC_PLAY` 空闲源挂起 + 按序切回）（🧩 关键编排积木）

#### 控制命令与执行原语
与 [`MonitorController.swift:721-727`](../macos/Sources/App/MonitorController.swift#L721) 和 [`MonitorController.java:320-329`](../android/src/com/monitorswitch/ble/MonitorController.java#L320) 现有切源链路完全一致（也可通过 `MtkDirectTool` Daemon 的 `SET_SOURCE <id>` 执行）：

```sh
# 将后置显示器切至未接线的空闲端口（例如 HDMI 2 = 24 或 USB-C = 30）
am force-stop com.xiaomi.mitv.tvplayer
am start -a com.xiaomi.mitv.tvplayer.EXTSRC_PLAY \
  -n com.xiaomi.mitv.tvplayer/.ExternalSourceActivity \
  --ei input <IDLE_SOURCE_ID> -f 0x10000000

# 待第 1 顺位显示器建立稳定拓扑（等待 2.5s + macOS CGGetOnlineDisplayList 确认）后，切回目标源
am force-stop com.xiaomi.mitv.tvplayer
am start -a com.xiaomi.mitv.tvplayer.EXTSRC_PLAY \
  -n com.xiaomi.mitv.tvplayer/.ExternalSourceActivity \
  --ei input <TARGET_SOURCE_ID> -f 0x10000000
```

输入源 ID 映射（核验自 [`Config.swift:7-12`](../macos/Sources/Core/Config.swift#L7) 与 [`MonitorController.java:639-641`](../android/src/com/monitorswitch/ble/MonitorController.java#L639)）：`23 = HDMI 1`、`24 = HDMI 2`、`29 = DP`、`30 = USB-C`。

#### 预期物理层 HPD 行为与待实测点
- **直接优势**：**现有 BLE 协议 `SOURCE <id>` 与无线 ADB 均已 100% 支持，无需升级 APK 即可立即使用**！
- **物理层关键待验证问题（明天实测核心观测项）**：
  - 当显示器从 `DP (29)` 切至未接线的 `USB-C (30)` 时，MTK 固件有两种可能实现：
    1. **释放型**：停止对非当前活跃端口维持 HPD/AUX，相当于软件拔线；切回 `DP (29)` 时重新拉高 HPD 建链（最理想，纯切源即可完成回避 + 重握手！）；
    2. **常驻型**：非活跃端口仍由 EDID EEPROM / SoC 保持 HPD 高电平（为防止主机切换窗口布局），此时仅切源不会迫使 Mac DCP 释放原端口，必须采用 **「路径 C 回避 + 路径 A/B HPD 脉冲」组合拳**！

#### 兼容性与副作用评估
- **兼容性**：现网 macOS/Windows/Android 三端零改造即可通过 `SOURCE <id>` 调用。
- **副作用**：切源时会弹出显示器原生源切换黑屏过渡（约 1~2 秒），且若目标空闲口正好接了另一台主机（如 Windows PC / PS5）会短暂切到该画面，因此在配置中应允许指定空闲回避口（或在 `status` 中核对未接线端口）。

---

### 2.5 候选路径 D：显示器端 `TvService` 级服务复位或电源状态脉冲（🛡️ 兜底调研）

核查本仓库 `TvServiceBridge.java`、`BootReceiver.java` 及 `Assets/MtkDirectTool.jar` 中的所有系统服务/电源相关符号：

1. **`TvService`（`mitv.internal.ITvService`）接口能力核查**：
   - 本仓库仅使用 `TRANSACTION_RUN_SYSTEM_COMMAND = 3`（执行特权 shell 命令），且 [`TvServiceBridge.java:31-33`](../android/src/com/monitorswitch/ble/TvServiceBridge.java#L31) 严格限制程序白名单为 `{"am", "cp", "input", "setprop", "settings", "/system/bin/app_process"}`。
   - `MtkDirectTool.jar` 内部虽存在 `transactTvService` / `queryTvServiceInt`（用于查询音频输出等内部事务号），但未发现公开文档化的「仅复位 HDMI/DP Sink PHY 而不重启整个 `TvService`」的轻量 Binder 事务号。直接 `kill` / 重启 `mitv.service` 风险极高（可能同时中断 `TvService` 自身与 `MtkDirectTool` 守护进程，且耗时数秒以上）。
2. **`power_picture_off`（图显息屏设置项）**：
   - 在 `MtkDirectTool.<clinit>` 中可见 `Settings.Global` 键 `power_picture_off`（小米电视的「息屏听歌 / 仅关画面」开关）。该开关通常仅关闭背光/面板输出而不进深度 STR 断网，**通常不会触发 HDMI/DP HPD 掉线**（仍可在白天通过 `status` 顺带观测其值，但预期不作为主 HPD 触发手段）。
3. **电源键脉冲（`input keyevent KEYCODE_SLEEP` → 延时 → `KEYCODE_WAKEUP`）**：
   - **明确不推荐作为主方案**：在 Redmi G Pro 27U（HyperOS）上，触发待机会使显示器进入 **STR（Suspend-To-RAM）** 深度休眠，导致 **Wi-Fi / ADB 断开、BLE 需依赖 `mitv.action.STR_BOOT_COMPLETED`（`BootReceiver.java:23`）与 `persist.appcontrol_w_mask`（`MonitorController.java:49-50`）在唤醒后数秒重连**；若在 STR 态下无法通过带外唤醒，将造成「发得出睡命令、发不出醒命令」的死锁风险！仅作为完全无其他手段时的理论最后兜底（且严禁在无人值守自动化中使用）。

---

### 2.6 四条候选路径综合对比矩阵

| 维度 | 路径 A：EDID 版本翻转脉冲 | 路径 B：VRR / FreeSync 翻转脉冲 | 路径 C：`EXTSRC_PLAY` 空闲源错峰 | 路径 D：`TvService` / 电源脉冲 |
|---|---|---|---|---|
| **核心原语** | `g_fusion_picture__dp_edid_version` / `g_fusion_picture__hdmi_edid_version` | `g_video__dp_adaptive_sync` / `g_video__freesync_switch` | `EXTSRC_PLAY --ei input <id>` / Daemon `SET_SOURCE` | `power_picture_off` / `KEYCODE_SLEEP`（风险高） |
| **物理 HPD 确定性** | **高**（规范强制 HPD 低脉冲重载 EDID） | **中高**（依赖固件对 VRR EDID 块的热重载行为） | **待实测**（取决于切离源时固件是否拉低原口 HPD） | **低 / 过重**（STR 会断网，非轻量 PHY 复位） |
| **`MtkDirectTool.jar` 现网支持** | ✅ 100% 原生支持（CLI + Daemon `QUERY`/`BATCH`/`SLEEP`） | ✅ 100% 原生支持（CLI + Daemon） | ✅ 100% 原生支持（现网 BLE `SOURCE` 亦直接支持） | ⚠️ 无专用 PHY 复位 API |
| **BLE 断网通道改动量** | 需新增白名单原子指令 `HPD_PULSE` | 同左（共用 `HPD_PULSE` 原子指令） | **零改动**（现网 `SOURCE` 指令直接可用） | 不建议接入 BLE |
| **副作用与恢复成本** | **极低**：自动写回原值即 100% 无损 | **中等**：可能联动切 `picture_mode` 至游戏模式，必须快照校验还原 `(mode, backlight, dimming)` | **低**：切源黑屏 1~2s；需避开已接线端口 | **高**：STR 休眠会导致 ADB/BLE 失联，存在无法唤醒风险 |
| **推荐定位** | **🥇 主 HPD 触发原语** | **🥈 主原语无效时的第一备选** | **🧩 与 A/B 组合完成双屏错峰清场** | **❌ 仅作调研排除/理论记录** |

---

## 3. 完整编排状态机设计（Topology Rebuild Orchestrator）

一旦明天白天实测确定最优 HPD 原语（预期为 **「路径 C 回避 + 路径 A EDID 脉冲」** 或纯路径 A/C），即可直接在 `MiDisplay` macOS 端与 Android BLE APK 端按以下架构落地「一键按序重建显示拓扑」功能。

### 3.1 可配置编排参数（支持双向顺序与动态间隔）

鉴于用户既验证过「先插第 1 台（DP 或 HDMI）→ 等 2.5s → 插第 2 台」，也希望比较 **「先 HDMI 后 DP」** 与 **「先 DP 后 HDMI」** 在不同接口组合下的建链速度与稳定性，编排器将顺序与时序全部参数化：

| 参数名 | 默认值 | 可调范围 / 取值 | 说明 |
|---|---|---|---|
| `orderedMonitors` | `[Monitor_1, Monitor_2]` | 任意 2 台已配置显示器顺位 | **谁第 1、谁第 2 完全可配**（支持 HDMI 优先或 DP 优先，亦可按「当前已在线者优先，掉线者后置」自动推导） |
| `staggerDelaySec` | `2.5` 秒 | `1.0s ~ 6.0s`（步进 `0.5s`） | 第 1 顺位确认上线后的稳定等待窗口；采用「事件确认 + 最小延时」双保险 |
| `hpdPrimitive` | `.edidPulse` | `.edidPulse` / `.vrrPulse` / `.sourceOnly` | 明天实测敲定默认值，保留回退能力 |
| `pulseHoldMs` | `800` ms | `400 ~ 1500` ms | 寄存器翻转后维持 HPD 低电平的持续时长 |
| `parkSecondMonitor` | `true` | `true` / `false` | 阶段 1 是否先将第 2 顺位切至空闲回避源（如 `HDMI 2 = 24` 或 `USB-C = 30`） |
| `restoreBuiltinSoftOff` | `true`（跟随历史） | `true` / `false` | 双 4K 稳定后，若 `MonitorSwitch.softDisabledDisplayIds` 曾记录内置屏软关闭，则自动保持内置屏软关闭 |
| `stepTimeoutSec` | `8.0` 秒 | `5.0s ~ 15.0s` | 单阶段等待 macOS `CGGetOnlineDisplayList` 拓扑变化的超时上限 |

### 3.2 编排状态机（Mermaid State Diagram）

```mermaid
stateDiagram-v2
    [*] --> Idle
    Idle --> Snapshot : 用户触发「一键重建拓扑」

    Snapshot --> ParkSecond : 快照双屏 source/mode/backlight/dimming/EDID/VRR 成功
    Snapshot --> Failed : 双屏均无可用带外通道(BLE/ADB均离线)

    ParkSecond --> TriggerFirst : 第2顺位切至空闲源回避(或跳过)
    ParkSecond --> Rollback : 第2顺位切源失败且不可忽略

    TriggerFirst --> WaitFirstOnline : 第1顺位切回目标源并执行 HPD_PULSE
    WaitFirstOnline --> StaggerHold : CGDisplayRegisterReconfigurationCallback 确认外接屏 >= 1
    WaitFirstOnline --> StaggerHold : 超时兜底(允许继续拉起第2顺位)

    StaggerHold --> TriggerSecond : 满足稳定窗口(默认 2.5s)

    TriggerSecond --> WaitBothOnline : 第2顺位切回目标源并执行 HPD_PULSE
    WaitBothOnline --> PostVerifyAndFinalize : 检测到 2 台外接屏均在线且稳定(>= 1.0s)
    WaitBothOnline --> Rollback : 超时未齐屏(记录详细拓扑诊断并确保原配置还原)

    PostVerifyAndFinalize --> Completed : 校验/还原画面参数 + 可选软关闭内置屏 + 刷新 DisplayIdentityMapper
    Rollback --> Failed : 幂等恢复两台显示器原 source/EDID/VRR/picture_mode
    Completed --> Idle
    Failed --> Idle
```

### 3.3 双屏错峰编排时序图（Mermaid Sequence Diagram）

```mermaid
sequenceDiagram
    autonumber
    actor User as 用户 / MiDisplay UI
    participant Orch as TopologyRebuildOrchestrator (macOS)
    participant CG as CoreGraphics / SkyLight (DCP 观测)
    participant M1 as 第1顺位显示器 (如 HDMI / BLE 或 ADB)
    participant M2 as 第2顺位显示器 (如 DP / BLE 或 ADB)

    User->>Orch: 触发按序重建(顺位 M1→M2, 间隔 2.5s)
    Orch->>CG: 采集初始拓扑快照 + 检查 trackedDisabledIds(内置屏状态)
    par 阶段 0：前置只读快照
        Orch->>M1: STATE / QUERY(source, picture_mode, backlight, dimming, edid, vrr)
        Orch->>M2: STATE / QUERY(source, picture_mode, backlight, dimming, edid, vrr)
    end

    rect rgb(245, 248, 255)
        Note over Orch,M2: 阶段 1：清场退让（消除并发带宽争抢）
        Orch->>M2: SOURCE <idle_source_id> (如 HDMI2=24 / USB-C=30)
        M2-->>Orch: OK (已切离目标源)
    end

    rect rgb(240, 252, 244)
        Note over Orch,M1: 阶段 2 & 3：拉起第 1 顺位 + 闭环拓扑观测
        Orch->>M1: 确认目标源 + 原子 HPD_PULSE <m1_port> (内部: alt → 800ms → orig)
        M1-->>Orch: OK (寄存器已 100% 写回原值)
        M1--)CG: 物理 HPD 低→高脉冲，触发 DCP Link Training
        CG-->>Orch: CGDisplayReconfigurationCallback + CGGetOnlineDisplayList (外接屏=1)
        Note over Orch: 等待稳定窗口 delay = 2.5s（事件确认 + 固定延时双保险）
    end

    rect rgb(255, 249, 240)
        Note over Orch,M2: 阶段 4：拉起第 2 顺位
        Orch->>M2: SOURCE <m2_target_source_id>
        M2-->>Orch: OK
        Orch->>M2: 原子 HPD_PULSE <m2_port> (内部: alt → 800ms → orig)
        M2-->>Orch: OK (寄存器已 100% 写回原值)
        M2--)CG: 物理 HPD 低→高脉冲，触发第 2 路 DCP Link Training
        CG-->>Orch: CGGetOnlineDisplayList (外接屏=2，双 4K 就绪)
    end

    rect rgb(248, 245, 255)
        Note over Orch,CG: 阶段 5：收尾校验与内置屏软关闭
        Orch->>M1: 校验 picture_mode / backlight / dimming 未漂移
        Orch->>M2: 校验 picture_mode / backlight / dimming 未漂移
        opt 原先软关闭了内置屏且双 4K 均活跃
            Orch->>CG: CGSConfigureDisplayEnabled(builtinId, false) (.forSession)
        end
        Orch->>User: 重建完成（刷新 DisplayIdentityMapper 双屏绑定与菜单栏状态）
    end
```

### 3.4 六大阶段关键工程细节

1. **前置快照（Snapshot）**：
   - 在触碰任何寄存器之前，完整记录两台显示器的 `(currentSource, pictureMode, backlight, localDimming, dpEdidVersion, hdmiEdidVersion, dpAdaptiveSync, freesyncSwitch)` 与 macOS 侧 `SystemDisplayInfo` 列表及 `UserDefaults["MonitorSwitch.softDisabledDisplayIds"]`；
   - 任何一步超时、取消或传输中断，均触发确定性回滚，确保用户配置 100% 幂等还原。
2. **阶段 1（清场退让）**：
   - 先对「第 2 顺位显示器」下发空闲源切换（默认从 `{23,24,29,30}` 中选择非当前源且配置为未接线的端口），避免其与第 1 顺位同时争夺 DCP 链路训练状态机。
3. **阶段 2（拉起第 1 顺位显示器）**：
   - 确保第 1 顺位位于其目标输入源，随后发送原子 `HPD_PULSE`（或仅在未在线时发送；若第 1 顺位已正常在线，亦可提供「仅重握手掉线屏」的快捷分支，具体视明天实测是否需要全量清场决定）。
4. **阶段 3（闭环拓扑观测）**：
   - 监听 `CGDisplayRegisterReconfigurationCallback`（参照 [`AppState.swift:360-368`](../macos/Sources/App/AppState.swift#L360)），并辅以 `250ms` 轮询 `CGGetOnlineDisplayList` 检查 `externalDisplays.filter(\.isOnline).count >= 1`；
   - 一旦确认第 1 台枚举完成，再等待 `staggerDelaySec`（默认 `2.5s`）的稳态窗口，复刻实测的物理稳定节奏。
5. **阶段 4（拉起第 2 顺位显示器）**：
   - 将第 2 顺位切回目标源并执行原子 `HPD_PULSE`，观测 `CGGetOnlineDisplayList` 直到 2 台外接屏全部在线（`isOnline && isActive`）。
6. **阶段 5（可选收尾：自动软关闭内置屏 + 恢复双屏绑定）**：
   - 校验：仅当 `externalActiveCount >= 2`（严格遵守 [`DisplayPower.swift:161-167`](../macos/Sources/Core/DisplayPower.swift#L161) 的 `DisplayPowerPolicy.canDisable` 防全黑策略）且用户原本软关闭了内置屏（`SystemDisplayManager.trackedDisabledKey` 包含 `builtinDisplayId` 或用户开启了「重建后自动关闭内置屏」偏好）时，调用 `SystemDisplayManager.setDisplayEnabled(builtinId, enabled: false, ...)` 保持内置屏软关闭；
   - 重新运行 `DisplayIdentityMapper.resolvedMonitorMap`（[`DisplayPower.swift:236-310`](../macos/Sources/Core/DisplayPower.swift#L236)），确保 160Hz / 144Hz 两台同型号屏幕的 `linkedDisplayId` 与左右空间标签依然准确绑定。

---

### 3.5 BLE / ADB 协议扩展草案（安全原子架构亮点）

> **为什么绝不能由 Mac 端分两条 BLE 命令分别发送「写备选值」和「写回原值」？**
> 蓝牙无线链路随时可能因干扰、距离或显示器瞬时忙而抖动断连。若 Mac 端先发了一条 `SET_EDID alt`，在等待 `800ms` 期间 BLE 断连，用户的显示器就会被永久留在降级后的 EDID/FreeSync 中间态（例如被锁在 4K 60Hz 或被切进游戏模式）！

因此，BLE 协议扩展必须采用 **显示器本地原子事务（Device-Local Atomic Pulse）** 设计：

#### 1. 新增 BLE 指令格式（兼容现网 `MAX_COMMAND_BYTES = 119` 与 `BleProtocol.swift`）

```text
HPD_PULSE <port_id> [mode] [hold_ms]\n
```

- **`port_id`（必填，强白名单）**：仅接受 `23`（HDMI 1）、`24`（HDMI 2）、`29`（DP）、`30`（USB-C），复用 `MonitorController.isSource(port_id)`；拒绝一切非枚举值或任意 MTK 键名字符串，杜绝协议层注入风险。
- **`mode`（可选，默认 `edid`）**：强白名单 `edid` 或 `vrr`：
  - `edid`：`23/24` → 映射 `g_fusion_picture__hdmi_edid_version`；`29/30` → 映射 `g_fusion_picture__dp_edid_version`。
  - `vrr`：`23/24` → 映射 `g_video__freesync_switch`；`29/30` → 映射 `g_video__dp_adaptive_sync`。
- **`hold_ms`（可选，默认 `800`）**：强限幅整数 `[400, 1500]`（毫秒），确保远低于 [`BleClient.swift:569`](../macos/Sources/Core/BleClient.swift#L569) 的 `5000ms` BLE 请求超时，防止客户端误判超时重连。

#### 2. 显示器端 Java 原子执行流（`MonitorController.java`）

```text
1. 参数白名单解析 → 映射到硬编码常量 registerKey（绝不接受外部传入 key 字符串）。
2. 通过本地 TCP Daemon (127.0.0.1:27891) 发送 QUERY 读取当前值 origVal 与快照 (picture_mode, backlight, dimming)；
   同时通过缓存/首次 getMinMax 获取该键合法区间 [minVal, maxVal]，计算相邻备选值 altVal != origVal。
3. 在 try-finally 语义下向本地 TCP Daemon 发送单条原子 BATCH（socket soTimeout = holdMs + 1500ms）：
     BATCH
     JNI_SET <registerKey> <altVal> 3
     REFRESH_PQ
     SLEEP <holdMs>
     JNI_SET <registerKey> <origVal> 3
     REFRESH_PQ
     END
   （若 Daemon 不可用回退到 TvService app_process，则由 Java 侧 try { set(alt) + refresh + sleep } finally { set(orig) + refresh } 强保证写回！）
4. 若 mode == vrr：等待 350ms 后复查 Settings.Global picture_mode；若偏离快照值则立即写回原 picture_mode 并复核背光/控光。
5. 返回精简 JSON（严格小于 LineBuffer 512B 上限）：
   {"ok":true,"cmd":"HPD_PULSE","port":29,"mode":"edid","orig":2,"alt":1,"restored":true}\n
```

#### 3. 向后兼容性与双通道回退

- **旧版 APK 无感兼容**：旧版 `BleControlService.java:688` 收到未识别的 `HPD_PULSE` 时返回 `{"ok":false,"cmd":"HPD_PULSE","err":"unknown_command"}`。
- macOS 端直接复用 [`TransportRouter.decideBleFallback`](../macos/Sources/Core/TransportRouter.swift#L35-L47)（`BleProtocol.isUnknownCommandError`）：**保持 BLE 在线不踢断连接**，自动将本次 `HPD_PULSE` 优雅回退至无线 ADB 通道执行（若无线 ADB 在线）；若用户仅启用蓝牙且未升级 APK，则清晰提示升级显示器端 `MiDisplayBLE.apk`。

---

## 4. 明天白天实机取证计划（Experiment Runbook）

明天连接 `1 台 HDMI + 1 台 DP` 后，请按以下顺序使用 [`macos/tools/probe_hpd_topology.sh`](../macos/tools/probe_hpd_topology.sh) 开展安全实机验证，并把结果回填至下表以敲定最终实现方案：

### 步骤 0：零写入基线体检（先做语法与 `--dry-run` 预演，再跑只读 `status`）
```bash
# 查看帮助与演练（完全不触碰网络与显示器）
./macos/tools/probe_hpd_topology.sh --help
./macos/tools/probe_hpd_topology.sh --dry-run status 192.168.x.101 192.168.x.102

# 真实只读基线采集（完全零写入！）
./macos/tools/probe_hpd_topology.sh status <HDMI屏IP> <DP屏IP>
```
**记录要点**：两台显示器各自 `mitv.tvplayer.hdmi.last.source`、`picture_mode`、以及 4 个目标寄存器（`dp_edid_version`、`hdmi_edid_version`、`dp_adaptive_sync`、`freesync_switch`）的**当前原值**与 **`getMinMax` 合法区间 `[min, max]`**。

### 步骤 1：单屏 EDID 脉冲取证（路径 A 核验）
```bash
# 1a. 先对 HDMI 屏做单次无损 EDID 脉冲（trap 强保证自动还原）
./macos/tools/probe_hpd_topology.sh pulse-edid <HDMI屏IP>

# 1b. 再对 DP 屏做单次无损 EDID 脉冲
./macos/tools/probe_hpd_topology.sh pulse-edid <DP屏IP>
```
**判定标准**：观察 8 秒内的 Mac `CGGetOnlineDisplayList` 实时日志，记录：
- 是否触发 `DISPLAY REMOVED → DISPLAY ADDED`（真实物理 HPD 重握手）？
- 从下发脉冲到 Mac 端重新枚举完成的端到端耗时（秒）？
- 写回原值后，4K 120Hz / HDR / 画面模式是否 100% 与脉冲前一致？
- **加测场景**：当某台屏当前已经处于「未枚举 / 无信号」故障态时，执行 `pulse-edid` 能否直接把它从黑屏拉回 `CGGetOnlineDisplayList`？

### 步骤 2：单屏 VRR / FreeSync 脉冲取证（仅在路径 A 无效或作对比时执行）
```bash
./macos/tools/probe_hpd_topology.sh pulse-vrr <目标屏IP>
```
**判定标准**：同样记录 8 秒内 Mac 拓扑变化耗时，并核验脚本自动恢复 `picture_mode` 是否成功消除游戏模式联动副作用。

### 步骤 3：双屏错峰编排全流程实测（验证顺序与最优间隔）
```bash
# 方案 1：先 HDMI (source=23) 后 DP (source=29)，间隔 2.5s
./macos/tools/probe_hpd_topology.sh stagger <HDMI屏IP> 23 <DP屏IP> 29 2.5

# 方案 2：先 DP (source=29) 后 HDMI (source=23)，间隔 2.5s
./macos/tools/probe_hpd_topology.sh stagger <DP屏IP> 29 <HDMI屏IP> 23 2.5
```
**判定标准**：在冷启动 / 休眠唤醒复现掉屏故障后，连续测试 3~5 轮，比较两种顺序及 `1.5s / 2.5s / 3.5s` 间隔的 100% 建链成功率。

### 实测记录模板（供明天填写）

| 测试项 | 目标机型/端口 | 原值 & Range | 是否触发 HPD 重枚举 | 建链耗时 (s) | 副作用 / 备注 |
|---|---|---|---|---|---|
| `pulse-edid` | HDMI 屏 (`source=23`) | 待测 | 待测 | 待测 | 待测 |
| `pulse-edid` | DP 屏 (`source=29`) | 待测 | 待测 | 待测 | 待测 |
| `pulse-vrr` | HDMI 屏 (`source=23`) | 待测 | 待测 | 待测 | 检查 `picture_mode` |
| `pulse-vrr` | DP 屏 (`source=29`) | 待测 | 待测 | 待测 | 检查 `picture_mode` |
| `stagger` (HDMI→DP, 2.5s) | 双屏 | — | 待测 | 待测 | 连续 3 次成功率 |
| `stagger` (DP→HDMI, 2.5s) | 双屏 | — | 待测 | 待测 | 连续 3 次成功率 |

---

## 5. 结论与下一步行动

1. **技术可行性结论**：经源码与 `Assets/MtkDirectTool.jar`（`v2.2`）字节码级核验，仓库现网内置工具**无需重新逆向或更换二进制**，即已原生支持对 `g_fusion_picture__dp_edid_version`、`g_fusion_picture__hdmi_edid_version`、`g_video__dp_adaptive_sync`、`g_video__freesync_switch` 四个关键寄存器的只读探测（`get` / `getMinMax` / `QUERY`）与原子脉冲写入（`BATCH` + `JNI_SET` + `REFRESH_PQ` + `SLEEP`）。
2. **关键避坑点**：
   - `MtkDirectTool` CLI 查合法范围的真实子命令是 **`getMinMax`**（不是 `range`）；
   - Daemon 读寄存器必须使用 **`QUERY`** 块（不存在 `JNI_GET`）；
   - 未来接入 BLE 通道时，必须采用显示器本地原子 `HPD_PULSE` 事务并放宽 `MonitorController.java` 中 `DAEMON_READ_TIMEOUT_MS`（当前 `600ms`），杜绝断连遗留中间态。
3. **下一步**：明天白天按第 4 节执行 `probe_hpd_topology.sh` 实机取证，锁定最优 HPD 原语与错峰顺位后，再另开正式开发分支将「一键重建拓扑」编排器与 `HPD_PULSE` BLE 协议落地到 `MiDisplay`。
