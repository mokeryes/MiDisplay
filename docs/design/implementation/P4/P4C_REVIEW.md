# P4c 阶段审校与交付验收记录（M6 `A01–A15` + M7 `S01–S11` + 100 项全量收官）

- **基线提交**：`9301b91`（`feat/ui-refactor` P4b 落盘基线）
- **被测代码提交**：`f7a382e`（`mission/372b-ui-p4c-audio-settings`，Wave 1–4 全部合入）
- **改动规模**：`git diff --shortstat 9301b91..f7a382e` → **43 files changed, 16,715 insertions(+), 206 deletions(-)**
- **L4 独立只读审计**：双路 `gemini-4-carbon-high`（`--mode plan` detached 只读快照 `@ c8bbbab`，因 `3p` 7D 配额处于红区按路由规范采用跨家族异构 Carbon High）分端逐行审计（`p4c-l4-audit-macos` + `p4c-l4-audit-windows`）
- **最终审校结论**：**P0 = 0 / P1 = 0（双端全部 2 P0 + 12 P1 与全部 7 项 P2 均已在 Wave 4 清零并经回归验证，且顺手修复 P4b 4 个 WinUI 类的 `m_alive` 声明顺序隐患）**；macOS 全量单测（`UIP4AudioSettings` 212 项断言）、通用架构构建（`x86_64 arm64`）与稳定签名（无 `cdhash`）全绿；Windows 全部 5 套纯 C++20 跨平台单测与静态红线全绿（Windows 实机 MSVC/WinUI 3 与双机实联/硬件按键/更新手测诚实标注为 `未执行（需实机）`）。**至此，全部 63/63 组件与 100/100 项原有业务功能均已完成原生双端迁移闭环（完整逐项清单见 [P4_MIGRATION_CHECKLIST.md](P4_MIGRATION_CHECKLIST.md)）。**

---

## 1. 交付范围与 26 项功能 / 14 组件核对（补齐 100/100）

### 1.1 M6 音频路由、混音与设备（`A01–A15`，组件 `Audio-01`–`Audio-09` + D14 前瞻插槽）

| 分组 | 迁移项 | macOS 实现 | Windows 实现 | 核对结果 |
| --- | --- | --- | --- | --- |
| 混音器摘要与显隐 | `A01`、`A03`、`A04`（`Audio-01`） | `UIP4AudioSettingsModel.swift` + `UIP4AudioComponents.swift` + `UIP4AudioPages.swift` + `UIP3QuickPanelView.swift` + `UIP4DisplayControlPage.swift` | `UIP4AudioSettingsModel.h` + `UIP4AudioPage.{h,cpp}` + `UIP3QuickPanel.cpp` + `UIP4DisplayPage.cpp` | 主输出音量/静音（禁滚轮）、在线输出快捷列表（同名设备附归属主机消歧、热插拔不误选）、展开/折叠与 `showAudioMixerInPanel` 显隐联动；`A01` 隐藏音频卡绝不停止后台音频且在快屏与 `.display` 实时恢复支持音频显示器的 `D05` 硬件音量滑杆（按位禁用 Batch 6 时亦不误隐藏 `D05`）；快音在 `A01=false` 时保留恢复卡片与控制中心跳转 |
| 视图偏好与调音块 | `A02`、`A08`、`A09`（`Audio-02`、`Audio-03`） | `UIP4AudioSettingsModel.swift` + `UIP4AudioComponents.swift` | `UIP4AudioSettingsModel.h` + `UIP4AudioPage.cpp` | 磁带 / 矩阵 / 转盘三向切换完全独立于全局主题（`Shell-07`），切换与主题重建零音频写命令；严格区分总输出音量、`D05` 显示器硬件音量、主机音源比例（`A08`）、输出设备音量（`A09`）、麦克风增益（`A10`）与只读有效电平；4 逻辑单位（pt / DIP）横拖状态机确保拖回起点绝不误静音、失焦/捕获丢失绝不补发静音、禁滚轮、横拖期间延后破坏性重建（`COMPONENTS.md` §4.2）；macOS 补齐键盘聚焦 + 方向键 ±1% + VoiceOver 可调值动作 |
| 场景磁带、触点矩阵与监听转盘 | `A05`、`A06`、`A07`（`Audio-04`、`Audio-05`、`Audio-06`） | `UIP4AudioComponents.swift` + `UIP4AudioPages.swift`（`.audio`） | `UIP4AudioPage.{h,cpp}`（`Page::Audio`） | 场景磁带翻面仅改所选输出音源集合、「完成」仅退出编辑态不重写路由；触点矩阵严格按 `(hostId, outputEndpointId)` 非行号发命令，4 态区分（未连接/已接通/已接通但静音/确认中，确认中防连击）且无障碍标签含双端名与状态；监听转盘采用每帧增量角累加（防 >180° 跳变）、`±1%` 微调（离线禁按）、禁滚轮、按 `(windowId, outputEndpointId, part)` 保持快音与控制中心独立实例（G10） |
| 麦克风输入与分发 | `A10`、`A11`（`Audio-07`） | `AudioMixerCoordinator.swift` + `UIP4AudioComponents.swift` + `UIP4AudioPages.swift`（快音 / `.io`） | `UIP4AudioPage.{h,cpp}`（快音紧凑版 / `Page::IO`） | 标题展开与右侧独立静音钮解耦；严格区分「已选中（精确匹配 `activeMicGlobalId`）」与「实际采集中（对齐真实采集管线有效消费端）」；多选接收主机绑定稳定 `hostId`（G03），离线主机停止发送并显示「部分目标离线（已暂停发送，不自动改派）」，新/替换主机绝不继承授权 |
| 音频偏好与防外放 HUD + D14 | `A12`、`A13`、`A14`、`A15`（`Audio-08`、`Audio-09` + D14） | `UIP4AudioComponents.swift` + `VolumeHUD.swift` + `UITransitionAdapter.swift` | `UIP4AudioPage.cpp` + `VolumeHud.h` + `App.cpp` | AEC 区分「允许自动开启」偏好与「当前生效」状态；虚拟麦克风区分 `unchecked/missing/ready`（「获取驱动」不标就绪，须重检）；音量键接管（Mac 保留 `Option` 调系统音量与权限入口；Win 失败自动回落真实态）；`Audio-09` HUD 仅只读主题着色（不抢焦点、绝不发解除静音/拓扑命令），耳机断连防外放保护（`A15`）在快音/`.audio`/`.io` 保留原因提示且切页/重绘不解除；D14 每输出延迟微调（ms）、蓝牙校准与 `Solo↔Sync` 插槽在后端未提供时完全隐藏零噪声 |

### 1.2 M7 通用设置、系统权限、软件更新与诊断日志（`S01–S11`，组件 `System-01`–`System-05` + `Audio-09`）

| 分组 | 迁移项 | macOS 实现 | Windows 实现 | 核对结果 |
| --- | --- | --- | --- | --- |
| 系统权限引导 | `S01`（`System-01`） | `UIP4SystemSettingsPages.swift`（`.permissions`）+ `OnboardingView.swift` + `UIP3ControlCenterWindow.swift` + `AppState.swift` | `UIP4SystemSettingsPages.cpp`（`Page::Permissions`） | **macOS**：精确使用 macOS 27+ 文案「辅助功能（设备控制和数据访问）」、本地网络与蓝牙；冷启绝不一次请求全部权限，打开引导窗不首弹本地网络；点「前往授权」与返回控制中心自动轮询复查（已发起过探测时重检无弹窗复查真实状态），支持返回来源页。**Windows**：严禁模拟 macOS 向导，直连共享防火墙（`N08`）与 `MiDisplayInputService`（`K06`）同源快照，UAC 取消/拒绝绝不报成功 |
| 启动与窗口偏好 | `S02`、`S03`（`System-02`） | `UIP4SystemSettingsPages.swift`（`.startup`） | `UIP4SystemSettingsPages.cpp`（`Page::Startup`） | 双端登录自启以系统真实回读为准（含失败原因与重检；Mac 含 `requiresApproval` 与打开登录项设置；Win 含提升权限计划任务）；Dock 显隐（`S03`）仅 macOS 展示（说明隐藏后菜单栏仍可呼出），Windows 严格隐藏 |
| 亮度键、热键录制与熄屏 HUD | `S04`、`S05`、`S06`、`S07`（`System-03` + `Audio-09`） | `UIP4SystemSettingsPages.swift`（`.keys`）+ `AppState.swift` + `VolumeHUD.swift` | `UIP4SystemSettingsPages.cpp`（`Page::Keys`）+ `UIP3ControlCenterWindow.cpp` + `App.cpp` + `VolumeHud.h` | **macOS**：F1/F2 接管 + 跟随鼠标/选中/固定屏，**固定外接屏离线时返回 `nil` 并保留已保存配置绝不静默改调其他屏**，隐藏 Win 独占 `S05`。**Windows**：跟随鼠标/选中/全部同步 + 独立 `Base-08` 亮度加/减热键录制（与 `K02` 冲突隔离、同步平衡 `SetHotkeysSuspended`、原键重绑防假冲突、不截断 800ms 三连 `Esc`）。双端完整呈现 `S06` 规则（连降停 1 → 松手再长按 3 秒倒计时熄屏 0 → 任意亮度键唤醒至 10）与 `S07` 非激活 HUD |
| 软件更新与签名确认 | `S08`、`S09`、`S10`（`System-04`） | `UIP4SystemSettingsPages.swift`（`.updates`）+ `AppState.swift`（复用 `AppUpdater.swift` / `UpdateChecker.swift`） | `UIP4SystemSettingsPages.cpp`（`Page::Updates`）+ `App.cpp`（复用 `Updater.h`） | 严格保留 SHA-256 与 `codesign --verify --deep --strict`；下载中可取消 → 校验中（100%!=已校验，隐藏取消钮）→ 安装中（不可取消，隐藏取消钮，退出前恢复软断开屏并覆盖重启/失败回滚）→ 失败保留手动下载链接；macOS 独有 `S10` 签名退化原生确认（增 `.awaitingSignatureConfirm` 映射，取消回到可更新态不安装），Windows 隐藏 `S10` 并保留安装器启动失败反馈 |
| 诊断与日志管理 | `S11`（`System-05`） | `UIP4SystemSettingsPages.swift`（`.logs`）+ `AppState.swift` | `UIP4SystemSettingsPages.cpp`（`Page::Logs`） | 展示日志体积、详细日志开关、打开日志目录、原生保存面板导出（严格区分取消保存 / 写入失败 / 导出成功）、**清空日志经二次确认（取消绝不清空，Esc 优先收起确认条）**；与 `D27` 脱敏兼容报告（`Display-11`）独立分卡呈现，绝不混为一谈 |

### 1.3 100/100 项与 63/63 组件总览收官

| 阶段 | 模块范围 | 功能项数 | 组件数 | 状态 |
| --- | --- | --- | --- | --- |
| P2 + P3（M0） | 主题引擎、`Base-01..12`、`Shell-01..07`、`E01–E10` | 10 | 19 | 已落盘 `feat/ui-refactor` |
| P4a（M1–M2） | 显示器控制与排列校准、`Display-01..11`、`Layout-01..05`、`D01–D27`、`L01–L09` | 36 | 16 | 已落盘 `feat/ui-refactor` |
| P4b（M3–M5） | 设备连接/KVM/剪贴板/文件传输、`Peer-01..07`、`File-01..07`、`N01–N08`、`K01–K08`、`C01–C04`、`F01–F08` | 28 | 14 | 已落盘 `feat/ui-refactor` |
| **P4c（M6–M7）** | 音频路由/混音/HUD 与通用设置/权限/更新/诊断、`Audio-01..09`、`System-01..05`、`A01–A15`、`S01–S11` | **26** | **14** | **本阶段完成（`f7a382e`）** |
| **全量合计** | **M0–M7（`batches = 255`，15 个可独立寻址目标）** | **100 / 100** | **63 / 63** | **全部迁移闭环 + `MIDISPLAY_LEGACY_UI=1` 完整回退** |

---

## 2. L4 独立只读审计检出项与闭环清单

### 2.1 macOS 审计（`p4c-l4-audit-macos`，`gemini-4-carbon-high` `@ c8bbbab`）

初审检出 **0 P0 / 7 P1 / 4 P2**；全部 **7 P1 + 4 P2** 已在 Wave 4（`564bcab`，合入 `f7a382e`）彻底清零并补齐回归单测（`UIP4AudioSettings` 增至 212 条断言）：

| ID | 级别 | 问题摘要 | 修复位置与闭环验证 | 状态 |
| --- | --- | --- | --- | --- |
| `P4C-MAC-P1-01` | P1 | `UIP4AudioRotaryKnob`、`UIP4AudioVolumeTile`、`UIP4AudioNoWheelSlider` 失焦取消后残余 `.onChanged`/`.onEnded` 可能误补发静音或重启拖动 | 三处自绘手势视图增加 `@State private var ignoreCurrentGestureUntilEnded = false` 锁存位，失焦取消置位后屏蔽后续帧并在 `.onEnded` 静默清零直接返回 | **已清零** |
| `P4C-MAC-P1-02` | P1 | `S04` 固定普通外接屏离线拔出后，`resolveUnifiedMediaKeyTarget` 跌落回退 `selectedController` 静默改调其他屏，且离线名称缺失 | `AppState.swift` 删除 `.monitor(id)` 未匹配时回退 `selectedController` 改为直接 `return nil`；`UIP4KeysSettingsPage` 反查缓存显示名 | **已清零** |
| `P4C-MAC-P1-03` | P1 | `S11` 导出日志保存面板点「取消」无反馈且残留旧横幅，`ExportResult` 未接入视图 | `AppState.swift` 提供返回 `SystemDiagnosticsModel.ExportResult` 的导出入口（取消清旧提示返回 `.cancelled`）；`UIP4LogsDiagnosticsPage` 接入渲染三态反馈 | **已清零** |
| `P4C-MAC-P1-04` | P1 | 新控制中心未置 `setSettingsVisible` 导致授权返回不自动轮询；`.permissions` 本地网络无法完成授权闭环且打开独立引导窗即首弹本地网络 | `UIP3ControlCenterWindowController` 同步 `setSettingsVisible(true/false)` + 窗口激活被动刷新；`setOnboardingVisible(true)` 与重检改为 `reprobeLocalNetwork: permissionManager.hasStartedLocalNetworkProbe`；本地网络「前往授权」先显式探测再开系统设置 | **已清零** |
| `P4C-MAC-P1-05` | P1 | 自绘主音量滑杆、调音块与监听旋钮缺失键盘聚焦与 VoiceOver 可调值动作 | 为 `UIP4AudioNoWheelSlider`、`UIP4AudioVolumeTile`、`UIP4AudioRotaryKnob` 补齐 `@FocusState`、`.focusable`、`.uiThemeFocusRing`、`.onMoveCommand`（±1%）与 `.accessibilityAdjustableAction` | **已清零** |
| `P4C-MAC-P1-06` | P1 | `Audio-07` 未收音误报「实际采集中」、`activeMic` 空时误落 `mics.first`、缺「部分目标离线」展示，且快音/`.io` 缺 `A15` 防外放提示 | 对齐 `isMicActivelyCapturing` 与真实有效消费端条件；`activeMic` 严格按 `activeMicGlobalId` 匹配；纳入离线 `pairedPeer` 渲染「部分目标离线」状态；`UIP4AudioSummaryCard` 对 `isSuspendedByDisconnect` 展示常驻只读 `UIBaseInlineNotice` | **已清零** |
| `P4C-MAC-P1-07` | P1 | `MIDISPLAY_UI_NEW=1` 下单机无外接屏点 Dock 图标重开漏回旧 `SettingsPanelController` | `AppState.openMainWindowOrOnboarding()` 在 `isNewShellEnabled` 下路由至 `adapter.openControlCenter(explicitRoute: Route(page: .display))` | **已清零** |
| `P4C-MAC-P2-01..04` | P2 | 矩阵 `pending` 连击保护与第 4 态图例；`BATCHES=63` 下 `D05` 防误隐藏；`summary.outputs` 过滤离线挂起设备 + `captureUnavailableHint` 透出；`UpdateUIState.awaitingSignatureConfirm` 映射 | `564bcab` 全部 4 项 P2 一并整改并补齐单测 | **已清零** |

### 2.2 Windows 审计（`p4c-l4-audit-windows`，`gemini-4-carbon-high` `@ c8bbbab`）

初审确认 **MSVC / WinUI 3 逐符号静态编译（`pch.h`、头文件、`Callbacks` 字段、系统库签名、`.vcxproj` XML）与 0 裸 `[this]` 全部通过**，同时精准检出 **2 P0 / 5 P1 / 3 P2**；全部 **2 P0 + 5 P1 + 3 P2**（含顺手排查出的 P4b 4 个类同款 `m_alive` 声明顺序隐患）已在 Wave 4（`4b49104`，合入 `f7a382e`）彻底清零并补齐 C++20 回归单测：

| ID | 级别 | 问题摘要 | 修复位置与闭环验证 | 状态 |
| --- | --- | --- | --- | --- |
| `P4C-WIN-P0-01` | P0 | 8 个新增 P4c 类（及 P4b 4 个类）`m_impl` 先于 `m_alive` 声明，初始化列表拷贝未构造 `m_alive` 触发 C++ UB / `0xC0000005` 崩溃 | 将全部 12 个 WinUI 页面类（`UIP4AudioPage.h`、`UIP4SystemSettingsPages.h`、`UIP4PeerPage.h`、`UIP4KvmPage.h`、`UIP4ClipFilesPage.h`）的 `m_alive` 移至 `private:` 最前面（严格先于 `m_impl` 与 `m_root`） | **已清零** |
| `P4C-WIN-P0-02` | P0 | `Audio-03` 调音块与 `Audio-06` 监听转盘在 `PointerReleased` 中先调 `ReleasePointerCapture` 同步重入 `PointerCaptureLost`，导致点击/拖动被吞、转盘旋转松手误静音 | `UIP4AudioPage.cpp` 在调用 `ReleasePointerCapture` 之前先读取状态、复位手势并调 `EndInteraction()`，再释放捕获并校验 `IsPointerInside` 后才允许静音 | **已清零** |
| `P4C-WIN-P1-01` | P1 | 既有 C++20 测试 `UIP4DisplayLayoutTests.cpp` 与 `UIP4LinkKvmTransferTests.cpp` 仍断言旧默认 `batches == 63u` | 更新两文件默认掩码断言为 `255u` 与 Batches 6..7 迁移真值，保留显式 `mask=63` 回退测试，全套 `clang++ -Wall -Wextra -Werror` 通过 | **已清零** |
| `P4C-WIN-P1-02` | P1 | 控制中心 `UIP4DisplayPage` 未接入 `A01` ↔ `D05` 互斥策略 | `UIP4DisplayPage.cpp` 接入 `AudioDeckVisibilityPolicy::ShouldShowDisplayHardwareVolume(state.showAudioMixerInPanel, proj.volume.supported)` 并对齐标题 | **已清零** |
| `P4C-WIN-P1-03` | P1 | 快捷面板「音频」Tab（`compactMode`）缺失紧凑版 `Audio-07` 麦克风输入与 `hostId` 分发区 | `UIP4AudioDeckView` 展开态底部补齐紧凑可折叠 `Audio-07`（标题展开/独立静音/禁滚轮增益/按稳定 `hostId` 多选接收端，全部 `[this, alive = m_alive]` + `EventTokenBag`） | **已清零** |
| `P4C-WIN-P1-04` | P1 | `UIP4KeysPage` 录制期切目标模式或点清除泄漏 `SetHotkeysSuspended(1)`，且原键重录因异步挂起产生假冲突 | 切模式与清除首行调 `CancelRecording()`；原键重绑跳过 `ProbeSystemRegisterHotKey`；新增同步 `syncCommand` 桥接 `App::Request` | **已清零** |
| `P4C-WIN-P1-05` | P1 | `UIP4AudioRoutePage` 的 `HeadphoneProtectionGuard` 未接入 `suspendedByDisconnect`，且磁带视图笼统标「离线」 | 接入 `suspendedByDisconnect` 驱动常驻只读保护提示（切页/重绘不清除），磁带视图精准标为「耳机断开 · 已静音保护」 | **已清零** |
| `P4C-WIN-P2-01..03` | P2 | 转盘增量角累加防 >180° 跳变 + 离线禁 `±1%` 钮；`ResolveHudThemePalette()` 统一 `SyncOverlayThemeTokens`/`ShowHud`/`PreviewHud`；`UIP4AudioIOPage`/`UIP4LogsPage` 接入单次 `Esc` 优先取消链并清理未用接口 | `4b49104` 全部 3 项 P2 一并整改并补齐 C++20 回归单测（`UIP4AudioSettings` 增至 411 项检查） | **已清零** |

---

## 3. 红线与合规核查结果（代码 SHA `f7a382e`）

- `core-rs/` 改动行数：**0 行**
- `windows/service/MiDisplayInputService.vcxproj` 改动行数：**0 行**
- `windows/TrayProtocol.h` 改动行数：**0 行**
- `windows/TrayHost.cpp` 改动行数：**0 行**
- 禁用色 `#0071E3` / `#007AFF` 扫描（全部改动文件）：**0 命中**
- Emoji 字符扫描（全部改动代码）：**0 命中**
- `git diff --check 9301b91..f7a382e`：**0 空白/冲突标记问题**
- Windows 新增 WinUI `.cpp` 裸 `[this]` 捕获扫描：**0 命中**（且全部 12 个 WinUI 页面类 `m_alive` 严格声明在 `m_impl`/`m_root` 之前）
- `windows/MonitorSwitch.vcxproj` XML 校验（`xmllint --noout`）：**通过**
- 默认零环境变量冷启、`MIDISPLAY_LEGACY_UI=1` 最高优先级熔断与 `MIDISPLAY_UI_BATCHES=63/75/223` 按位回退：**全部通过**
