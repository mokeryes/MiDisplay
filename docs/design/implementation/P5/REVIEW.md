# P5 阶段审校与交付验收记录（开放双主题在线切换 `Liquid Glass` ↔ `Hybrid Neumorphism` 与全量验收准备）

- **基线提交**：`e807ae5`（`feat/ui-refactor` P4c 落盘基线）
- **被测代码提交**：`3faf827`（`mission/cf53-ui-p5-dual-theme-live`，Wave 1–4 全部合入）
- **改动规模**：`git diff --shortstat e807ae5..3faf827` → **45 files changed, 10,191 insertions(+), 435 deletions(-)**
- **L4 独立只读审计**：双路 `gemini-4-carbon-high`（`--mode plan` detached 只读快照 `@ c629ac8`，因 `3p` 7D 配额处于红区按路由规范采用跨家族异构 Carbon High）分端逐行审计（`p5-l4-macos` + `p5-l4-windows`）
- **最终审校结论**：**P0 = 0 / P1 = 0（双端全部 8 项 P1 与全部 8 项 P2 均已在 Wave 4 清零并经回归验证）**；macOS 全量单测（含 `UIP5DualThemeLiveTests` `TH01–TH12`）、通用架构构建（`x86_64 arm64`）与稳定签名（无 `cdhash`）全绿；Windows 全部 6 套纯 C++20 跨平台单测（含 `UIP5DualThemeLiveTests` 1,342 项检查）与静态红线全绿；默认冷启入口严格维持旧界面且保留 `MIDISPLAY_LEGACY_UI=1` 最高优先级救援开关（不提前进入 P6，停靠 `feat/ui-refactor` 等待用户在 Mac 上完整体验新版全功能与双主题实时切换）。

---

## 1. P5 核心交付范围核对

### 1.1 `Shell-07` 主题中心与在线一键切换（双端对齐）
- **内置双主题与独立外观模式**：正式解锁 `Liquid Glass`（默认）与 `Hybrid Neumorphism`（混合新拟态）实时切换，外观模式（`跟随系统` / `浅色` / `深色`）与主题 ID 严格解耦；实时响应系统明暗变更与「降低透明度 / 减少动态效果 / 增加对比度」辅助功能。
- **一键应用与隔离预览**：点击主题卡/应用按钮直接切换（无额外确认框，重复点击当前已生效主题与模式为 no-op）；点击「预览」打开本地固定示例隔离预览弹层（零真实设备、零业务命令、零配置写盘，支持预览专用浅/深切换、预览内「应用此主题」保留用户原外观模式、「关闭」或 `Esc` 零写入退出且不覆盖在途应用请求）。
- **G08「恢复默认」与防崩溃循环**：仅重置 `themeId = "liquid-glass"` 与 `appearance = "system"`，严格保留 E07 面板模块显隐、辅助功能设置、音频路由视图与全部设备/协同配置；新增独立 `MiDisplay.UI.ThemePendingVerify` 首次绘制防崩溃循环标记（macOS 经 `CATransaction.setCompletionBlock` 确认提交后清除，Windows 由托盘宿主在提交确认落盘后清除），异常中断跳过故障 `(id, version)` 沿 `active → previous → liquid-glass → minimal-monochrome` 降级且绝不覆写 `MiDisplay.UI.ThemeRecord`；启动回退后 `Shell-07` 仍保持「恢复默认」可达以修复失效落盘记录。
- **拖拽与活跃交互安全点保护（`COMPONENTS.md` §4.2 / `TH06`）**：双端主题协调器均由单布尔升级为**引用计数 + 命名令牌**安全点守卫（覆盖亮度/对比度/显示器音量滑杆、音频主/麦滑杆、4pt/DIP 调音块、监听转盘、物理排列画布拖拽、实屏校准会话、快捷键录制、风险确认弹窗与外部配置链接确认）；交互期间推迟破坏性重建（含系统明暗变化延迟应用），展示 `"当前操作结束后应用"` 并允许显式取消，安全点到达后原子提交最新有效请求。

### 1.2 双端主题事务、全窗口/浮层同步与 Windows 零 WinRT 托盘隔离
- **macOS（单进程统一协调器）**：`UIP3ThemeRuntime` 接入真实 `UITransition.Preferences` 持久化（启动严格零写盘，未来 `recordVersion > 1` 与损坏记录原字节绝不覆写，持久化失败自动新序号回滚并提示 `"主题设置未保存"`）、真实 `CFBundleShortVersionString` 版本读取与 `TH12` 确认落盘单次 VoiceOver 播报；主控制中心、独立 Dock 主窗（`MainWindowController`）、菜单栏快捷面板与右键弹窗（实时同步 `panel.appearance` 与 `26pt ↔ 18pt` `cornerRadius`）、屏幕识别卡（`DisplayIdentifierOverlay` 与 `DisplayIdentifyOverlayController`）、实屏标尺（`ScreenCalibrationOverlay`）、光标门户（`CursorPortalOverlay`）、传输胶囊（`TransferCapsuleView`）与媒体键 HUD（`VolumeHUD`）全量实时无闪烁重绘且订阅成对释放零泄漏。
- **Windows（托盘宿主权威提交 + 跨进程事务）**：
  - 新增纯 C++20 `windows/UIThemeTransaction.h`（零 `<windows.h>` / 零 WinRT / 零 WinUI）：以 `UITheme::StrictJsonParser` 实现零 WinRT `ThemeRecordCodec` 与 `PendingVerifyCodec`，彻底移除 `TrayHost.cpp` 中的 `UIThemeRecord.h` 与 `RoInitialize`（同步根治 D13/N5 托盘内存隐患，坚守 `< 15 MiB` 预算与零 WinUI/XAML/d3d11 红线）。
  - 在 `windows/TrayProtocol.h` 零改动 `Snapshot` 与既有 `Command` ABI 的前提下，新增版本化主题控制消息 `ThemeRequestId = 8`、`ThemePhaseId = 9`、`ThemeAckId = 10`（全平凡可复制 POD）；实现 6 阶段权威提交、有界准备/提交超时（明确排除 UI 安全点等待与宿主实屏校准期）、陈旧 `(sessionId, sequence)` ACK 过滤、UI 断开回滚宿主浮层（绝不重启托盘）、UI 重连/晚启先发完整权威 `Sync` 再渲染；`UIP3QuickPanel`/`UIP3ContextMenu`/`UIP3ControlCenterWindow`/`ScreenCalibrationOverlay`/`VolumeHud`/`TransferCapsuleHud` 全部支持热重绘，`package.ps1` 增加双主题 `theme.json` 打包强制校验。

### 1.3 Hybrid Neumorphism `G01–G12` 核对
- 内容底板严格保持不透明 `solid`（macOS `UIBaseGroup` / Windows `UIThemeWinAdapter`）；仅可交互控件（按钮、开关、选项组、滑杆）具备克制的 `color.rim`/`color.shadow` 触感反馈；`Base-11` 与 HUD 进度条严格扁平零阴影；高对比度、降低透明度、减少动态效果自动退化为清晰轮廓与焦点环；全量变更文件扫描 **0 个 `#0071E3`/`#007AFF` 禁用蓝**、**0 个 Emoji**。

---

## 2. Wave 3 双路 L4 独立只读审计检出项与 Wave 4 闭环清单

### 2.1 macOS 审计（`p5-l4-macos`，`gemini-4-carbon-high` `@ c629ac8`）

初审检出 **0 P0 / 3 P1 / 4 P2**；全部 **3 P1 + 4 P2** 已在 Wave 4（`b00e091`，合入 `a25d0aa`）清零并补齐回归单测：

| ID | 级别 | 问题摘要 | 修复位置与闭环验证 | 状态 |
| --- | --- | --- | --- | --- |
| `P5-MAC-P1-01` | P1 | 启动异常回退至 `liquid-glass + .system` 后，`ThemeCenterSkeletonState.canRestoreDefault` 仅比对内存态导致「恢复默认」与「液态玻璃」按钮双禁用，无法落盘修复磁盘失效记录（TH10） | `UIP3ShellModel.swift` 将 `lastCommittedRecord` 偏离、`startupFallbackNotice != nil` 与 `startupSkippedCrashTheme != nil` 纳入 `canRestoreDefault`；`UIThemeCoordinator.swift` 确认落盘后清除回退提示；`UIP5DualThemeLiveTests.swift` 补齐两类启动回退的 `canRestoreDefault == true` 断言 | **已清零** |
| `P5-MAC-P1-02` | P1 | `externalUrlConfirm` 在切页与关闭控制中心时漏清，导致 `"confirm.dialog"` 安全点令牌泄漏并抢占隔离预览 `Esc`（TH06 / G11） | `UITransitionAdapter.swift` 切页与 `UIP3ControlCenterWindow.swift` `windowWillClose` 在 `!externalUrlProvisionBusy` 时统一调 `cancelExternalUrlProvision()`，并收敛 `syncConfirmDialogInteractionToken()` 仅在等待确认阶段持有令牌 | **已清零** |
| `P5-MAC-P1-03` | P1 | `UIBaseRangeSlider` 缺少 `@GestureState` 手势中断与窗口失焦兜底，系统打断拖拽时泄漏 `"display.*"` 安全点令牌（TH06） | `UIBaseComponents.swift` 为 `UIBaseRangeSlider` 补齐 `@GestureState isDragGestureActive` 取消检测与 `NSWindow.didResignKeyNotification` 中止回调，`windowWillClose` 同步兜底释放显示滑杆令牌 | **已清零** |
| `P5-MAC-P2-01` | P2 | `UIP3ThemeRuntime.makeCatalog` 生产态无条件回退 CWD `./themes`，且 `Catalog.loadDirectory` 覆写内置 `hybrid-neumorphism` 的 `isBuiltin` 标记 | 仅显式开发/预览环境变量允许 CWD 回退；`Catalog` 保护内置 `liquid-glass` 与 `hybrid-neumorphism` 的 `isBuiltin = true` 并补单测 | **已清零** |
| `P5-MAC-P2-02` | P2 | 隔离预览模态框未屏蔽背景键盘焦点链、关闭钮缺焦点环、`cardFocused` 死状态及主题卡主体点击未联动 | 模态打开时对底层主内容施加 `.disabled(true)` + `.accessibilityHidden(true)`，补齐关闭钮焦点环与主题卡主体点击应用 | **已清零** |
| `P5-MAC-P2-03` | P2 | 首次绘制标记经裸 `DispatchQueue.main.async` 可能早于图层提交；仅开 M0 批次时浮层色板未同步 | 改为 `CATransaction.setCompletionBlock` 后派发 `markFirstRenderCompleted`；只读浮层色板同步改由 `isNewShellEnabled` 控制 | **已清零** |
| `P5-MAC-P2-04` | P2 | `UIP5DualThemeLiveTests` 缺少启动回退后 `Shell-07` 恢复默认可达性与跨页令牌清理断言 | 补齐启动崩溃跳过/主题缺失回退 `canRestoreDefault` 与跨页令牌回收回归测试 | **已清零** |

### 2.2 Windows 审计（`p5-l4-windows`，`gemini-4-carbon-high` `@ c629ac8`）

初审确认 **MSVC C++20/WinUI 3 静态编译、托盘零 WinRT/WinUI 隔离、`TrayProtocol.h` ABI 零破坏、0 裸 `[this]`、0 禁用蓝、0 Emoji 全部通过**，检出 **0 P0 / 5 P1 / 4 P2**；全部 **5 P1 + 4 P2** 已在 Wave 4（`950f878`，合入 `3faf827`）清零并补齐 C++20 回归单测：

| ID | 级别 | 问题摘要 | 修复位置与闭环验证 | 状态 |
| --- | --- | --- | --- | --- |
| `P5-WIN-P1-01` | P1 | `UIThemeTransaction::ComputeOverlayColors` 浮层 4 色语义与 `App::SyncOverlayThemeTokens` 不一致，致浅色模式下实屏校准标尺与跨屏光晕黑底黑字不可见（TH08） | 对齐 `darkTone = dark ? surface : ink`、`lightTone = dark ? ink : surface`、`accent = color.positive`（Jade），补齐浅/深双模式单测断言 | **已清零** |
| `P5-WIN-P1-02` | P1 | 启动异常回退后点击「恢复默认」被 `matchesActive` 短路跳过无法落盘修复，且成功切换后 `startupFallbackNotice` 未清除（TH10 / G08） | `HostThemeCoordinator` 新增 `activeMatchesPersisted_` 追踪并在落盘成功后清空回退提示；`ThemeCenterSkeletonState` 与 `UIP3ThemeRuntime` 增加 `PrepareOptimisticRestoreDefault()`；补齐回归单测 | **已清零** |
| `P5-WIN-P1-03` | P1 | `TrayHost::HandleThemeRequestFromUi` 异步消费队列未校验 `IsUiConnected()` 与 `payload.sessionId`，UI 断连/重连窗口存在误走无头直写或跨会话串台风险（TH09） | 入口补齐 `!uiPolicy.enabled || !endpoint || !m_themeHost.IsUiConnected()` 与 `sessionId == m_themeHost.AppSessionId()` 严格门控 | **已清零** |
| `P5-WIN-P1-04` | P1 | `Shell-07` 全部 5 处触发入口忽略 `SendThemeRequest` 返回值，150ms `SendMessageTimeoutW` 超时后界面卡死在「切换中」（TH09 / G11） | `UIP3ThemeRuntime` 新增 `FailOptimisticRequest(...)`，5 处入口检查返回值失败即刻回退可重试错误提示 | **已清零** |
| `P5-WIN-P1-05` | P1 | `VolumeHud::SetThemePalette` 缺幂等短路致高频快照冗余重绘、与 `ShowDisplayIdentify` 共用 `m_mode` 互相污染，且漏重绘可见的 `Layout-03` 识别卡（TH08） | 增加调色板相等 O(1) 幂等短路；`ShowDisplayIdentify` 保护并恢复主胶囊 `m_mode`；缓存 `IdentifyCardInstance` 显示参数并在调色板变更时同步重绘全部可见识别卡 | **已清零** |
| `P5-WIN-P2-01` | P2 | `MonitorSwitch.vcxproj` 漏登记 `<ClInclude Include="UIThemeTransaction.h" />` | 已补入 `.vcxproj` 并经 `xmllint --noout` 校验通过 | **已清零** |
| `P5-WIN-P2-02` | P2 | WinUI 根容器未同步 `RequestedTheme`，应用与系统明暗相反时原生输入光标/滚动条极性错配 | `UIP3ControlCenterWindow`/`UIP3QuickPanel`/`UIP3ContextMenu` 同步 `m_root.RequestedTheme(...)` 及 `DWMWA_USE_IMMERSIVE_DARK_MODE` | **已清零** |
| `P5-WIN-P2-03` | P2 | `HandleHostRollback` / `HandleHostConfirmed` 在活跃交互期间跳过 `m_coordinator.CancelPending()` | 移出 `if (!IsInteractionActive())` 之外无条件清理候选 | **已清零** |
| `P5-WIN-P2-04` | P2 | `UIP4DisplayPage.h`/`UIP4LayoutPage.h`/`App.h` 中 `m_alive` 声明序未统一前置对齐 D29 | 统一将 `m_alive` 前置声明于 `m_impl` / `m_root` 之前 | **已清零** |

---

## 3. 红线与合规核查结果（`@ 3faf827`）

- **`core-rs/`、`VERSION.txt`、`windows/Version.h`、`windows/installer/MonitorSwitch.iss`**：0 改动。
- **默认入口与救援开关**：无环境变量冷启仍 100% 保持旧界面（不提前切 P6）；`MIDISPLAY_LEGACY_UI=1` 仍为最高优先级救援开关。
- **DESIGN.md 合规**：全量 45 个变更文件扫描 **0 Emoji**、生产代码 **0 违规 `#0071E3`/`#007AFF` 蓝**（唯一命中为 `IsBannedDesignBlue` 校验常量本身）。
- **macOS 构建与签名**：通用二进制 `x86_64 arm64`、`codesign --verify --deep --strict` 通过、稳定 DR 锚定 `subject.OU = R743M6RVJ8` 且不含 `cdhash`。
- **Windows 隔离与工程检查**：`windows/TrayHost.cpp` 零 WinUI/XAML/WinRT/`d3d11`/`RoInitialize`；`windows/MonitorSwitch.vcxproj` XML 合法；`git diff --check` 0 违规。
