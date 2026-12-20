# P4a 阶段审校与交付验收记录（M1 `D01–D27` + M2 `L01–L09`）

- **基线提交**：`0ce1df8`（`feat/ui-refactor` P3 落盘基线）
- **被测代码提交**：`df92137`（`mission/63a8-ui-p4a-display-layout`，Wave 1–4 全部合入）
- **改动规模**：`git diff --shortstat 0ce1df8..df92137` → **41 files changed, 22,129 insertions(+), 1,019 deletions(-)**
- **L4 独立只读审计**：双路 `claude-opus-5-5-medium`（`--mode plan` detached 只读快照 `@ 5402c4a`）分端逐行审计（`p4a-l4-macos` + `p4a-l4-windows`）
- **最终审校结论**：**P0 = 0 / P1 = 0（已全部清零并通过回归验证）**；macOS 全量单测、通用架构构建与稳定签名全绿；Windows 纯 C++20 跨平台单测与静态红线全绿（Windows 实机 MSVC/WinUI 3 与双端真机物理硬件手测诚实标注为 `未执行（需实机）`）

---

## 1. 交付范围与 36 项功能 / 16 组件核对

### 1.1 M1 显示器控制（`D01–D27`，组件 `Display-01`–`Display-11`）

| 分组 | 迁移项 | macOS 实现 | Windows 实现 | 核对结果 |
| --- | --- | --- | --- | --- |
| 身份与调节 | `D01–D06` | `UIP4DisplayLayoutModel.swift` + `UIP4DisplayComponents.swift`（`Display-01`–`03`）+ `UIP3QuickPanelView.swift` | `UIP4DisplayLayoutModel.h` + `UIP4DisplayPage.cpp` + `UIP3QuickPanel.cpp` | 稳定身份选择（`smart:`/`external:`/`builtin:`/`virtual:`/`offline:`），内置 0..100 与外接 1..100 + `.unknown`/sleeping 隔离，对比度切屏无串值，`D05` 显示器音量与音频路由卡互斥显隐，`D06` 仅智能屏且受 HDR/在线门控 |
| 切源与保护 | `D07–D12` | `Display-04`/`05` + `UITransitionAdapter.swift` | `Display-04`/`05` + `UIP3QuickPanel.cpp` + `UIP4DisplayPage.cpp` | 智能屏/多屏同步/普通 DDC 切源（含单向提示与对端拉回），`D10` 区分 `softDisconnected`/`zeroBrightness`/`inputSwitched` 三因与最后活跃屏保护，`D11` 仅 macOS 拓扑重建并防重入（Windows 不显示死控件），`D12` 唤醒与防全黑状态同步 |
| 目录、无线与蓝牙 | `D13–D22` | `Display-06`/`07`/`08` + `UIP4DisplayControlPage.swift` + `AppState.swift` URL 确认钩子 | `Display-06`/`07`/`08` + `UIP4DisplayPage.cpp`（`D22` 仅 macOS） | 物理映射互换与布局拖拽语义分离，离线配置保留不自动删除，删除需配置名 `Base-12` 确认，`D17` 同时提供拖拽/点击与键盘目标选择，ADB 草稿与提交分离，BLE 凭据经 `Base-07` 密文域 + 全路径脱敏零回显，`D21` 鉴权失败横幅直达目标设备，`D22` 复用 `BleProvisioner.parseProvisionURL` + `requestId` 校验与 `Base-12` 确认（取消 0 部署） |
| 能力、调光、端口与报告 | `D23–D27` | `Display-09`/`10`/`11` + `SafePortLearningController` | `Display-09`/`10`/`11` + `SafePortLearningController` + `SwitchDdcInputByTargetId = 6` | 重测保留上次已知能力且 `unknown != supported`，Gamma/Alpha 调光与快捷面板同步，8/16-bit 及 `0xF4` 自定义端口与锚定保护；**G01 `D26` 安全端口学习**：排除锚定端口、单屏风险确认、试切仅绑定目标身份且忽略同步开关（Windows 侧 `isTrial=1` 抑制 Soft KVM/对端中继）、取消 0 命令、拔屏中止不改派、显式确认保存；`D27` 显式标注「兼容报告」与日志分离（Windows 同步支持 Markdown 导出） |

### 1.2 M2 桌面排列、识别与实屏校准（`L01–L09`，组件 `Layout-01`–`Layout-05`）

| 组件 / 迁移项 | macOS 实现 | Windows 实现 | 核对结果 |
| --- | --- | --- | --- |
| `Layout-01`（`L01`/`L02`） | `UIP4LayoutComponents.swift` + `UIP4LayoutCalibrationPage.swift` + `.home` 只读复用 | `UIP4LayoutPage.cpp` + `UIP3ControlCenterWindow.cpp` `.home` 只读复用 | 物理毫米等比画布，覆盖空态/单机多屏/跨机/旋转/负坐标/混合 DPI；拖动粗排含 12mm 磁吸预览、松手防重叠、键盘方向键微调 + 显式完成/取消；热插拔/手势中断与 `Esc` 清理草稿且释放捕获 |
| `Layout-02`（`L03`/`L04`） | `UIP4LayoutComponents.swift`（排列页内） | `UIP4LayoutPage.cpp`（排列页内） | EDID 估算与手锁对角英寸（5–200" 预设/自定义/还原 EDID）即时刷新画布比例，不干扰远程 KVM；「按物理尺寸跨屏」开关与 PPI 推荐徽章严格独立于远程 KVM |
| `Layout-03`（`L05`） | `DisplayIdentifierOverlay.swift`（接入可选 P2 主题色板） | `VolumeHud.h/.cpp`（接入 `OverlayThemeTokensId = 7` 可选色板） | 点击穿透、不抢焦点、自动消失，标题与选择器一致；旧 UI 路径 100% 保持原样 |
| `Layout-04`（`L06`/`L09`） | `UIP4LayoutComponents.swift` + `UIP3QuickPanelView.swift` + `UIP3ControlCenterWindow.swift` | `UIP4LayoutPage.cpp` + `UIP3QuickPanel.cpp` + `UIP3ControlCenterWindow.cpp` | 共享 `>= 2` 活跃屏门禁（不足/就绪/本机校准中/对端占用），禁止重复发起；`L09` 协同/设备页一键跳转「排列与校准」并保留 `ReturnToSource` 返回上下文 |
| `Layout-05`（`L07`/`L08`） | `ScreenCalibrationOverlay.swift`（仅视觉色板接入 P2 主题） | `ScreenCalibrationOverlay.h/.cpp`（仅视觉色板接入 `OverlayThemeTokensId = 7`） | 物理毫米坐标、标尺刻度、命中区几何 0 改动；单次 `Esc` 仅放弃未松手草稿并退出校准、保留全部已提交坐标，热插拔/断连/三连 `Esc` 彻底清理捕获 |

---

## 2. L4 独立只读审计检出项与闭环清单

### 2.1 macOS 审计（`p4a-l4-macos`，`claude-opus-5-5-medium` `@ 5402c4a`）

检出 **0 P0 / 10 P1 / 14 P2**；全部 **10 项 P1** 与 **5 项关键 P2** 已在 `46873f8`（合入 `df92137`）清零并补齐回归单测：

| ID | 级别 | 问题摘要 | 修复位置与闭环验证 | 状态 |
| --- | --- | --- | --- | --- |
| `P4A-MAC-P1-1` | P1 | `D22` 外部 URL 解析弱于旧版 `BleProvisioner.parseProvisionURL`（缺少 `host == "provision"`、严格 IPv4、换行过滤与 40 字截断） | `UIP4DisplayLayoutModel.swift` + `UITransitionAdapter.swift` 统一调用/复用 `BleProvisioner.parseProvisionURL` 同等规则，并补齐核心单测 | **已清零** |
| `P4A-MAC-P1-2` | P1 | `D22` 待确认请求无 `requestId`，新 URL 覆盖 pending 或异步完成回调误清后续请求 | 为 `ExternalUrlConfirmState.Descriptor` 增加 `requestId`，实现 `confirm(expected:)`，pending/busy 期间拒绝新 URL 且解析失败绝不清空现有 pending | **已清零** |
| `P4A-MAC-P1-3` | P1 | `D26` 风险确认后未复核目标在线/DDC 能力，且忽略 `switchInputSource` 失败返回值仍启动倒计时 | `UIP4DisplayComponents.swift` 在 `onConfirm` 严格复核 `activeExternalScreenIds`、`display.isActive`、`backendKind == .ddc` 与 `switchInputSource` 返回 `true`，失败立即取消试切并报错 | **已清零** |
| `P4A-MAC-P1-4` | P1 | `D26` 试切进行中时「直接保存/移除/还原默认/其他候选试切」仍可点击并冲掉试切状态 | 风险确认/试切激活期间禁用上述破坏性入口，且 `rebuildLearningController()` 保留进行中的试切态仅刷新端口数据，新增核心回归单测 | **已清零** |
| `P4A-MAC-P1-5` | P1 | `D10` `!display.isActive` 先行返回 `.softDisconnected`，导致 `.inputSwitched` 死分支 | `UITransitionAdapter.swift` 在 `!display.isActive` 时先判对端中继拉回且非本地追踪软断开 → `.inputSwitched`，智能屏对端占口亦判 `.inputSwitched` | **已清零** |
| `P4A-MAC-P1-6` | P1 | `L01` 混合 DPI 映射键用 `hostId:key` 与 `UnifiedDisplayPlacement.id`（`hostId#displayKey`）不匹配导致恒显 `1×` | `UIP4LayoutComponents.swift` 改为 `"\(hostId)#\(info.stableSettingsKey)"` 并补齐单测 | **已清零** |
| `P4A-MAC-P1-7` | P1 | `L02` 画布拖拽中断或热插拔未重置 `activeDragNodeId` / `isKeyboardNudgeMode` | `UIP4LayoutComponents.swift` 引入 `@GestureState` 中断兜底与 `onChange(of: sourcePlacements.map(\.id))` 自动取消草稿并清态 | **已清零** |
| `P4A-MAC-P1-8` | P1 | `L02`/`L08` 控制中心 `Esc` 未取消画布拖拽或键盘微调草稿 | `UITransitionAdapter` 暴露 `layoutDraftActive` / `cancelLayoutDraft()` 并接入 `UIP3ControlCenterWindow` `hasActiveDragOrConfirm` | **已清零** |
| `P4A-MAC-P1-9` | P1 | `L02` 键盘微调在 macOS 13 未显式聚焦，方向键可能不生效 | `UIP4LayoutComponents.swift` 增加 `@FocusState var nudgeFocused` 并在 `beginKeyboardNudgeSession` 主动置焦 | **已清零** |
| `P4A-MAC-P1-10` | P1 | `D01` 快捷面板 `offline:`/`smart:` ID 未归一化且 `synchronize()` 误清非 summary 深链 | `UIP3QuickPanelView.swift` 与 `UITransitionAdapter.swift` 归一化身份并按 `allDisplayIdentityItems()` 校验 `.display` 深链 | **已清零** |
| `P4A-MAC-P2-1/6/9/11/14` | P2 | `builtin:` 缺 UUID 统一键、`restartAndReconnect` 失败重置 `isConnecting`、倒计时 `.common` RunLoop 与切回提示、`L08` 准确文案、`calibrationEntryState` 对齐 `canStartCalibration` 与清理弱引用表 | 同批次 `46873f8` 全部整改落地 | **已整改** |
| 其余 9 项 macOS P2 | P2 | 目录分组标题、ScrollViewReader 锚点滚动、单向提示细化、对端 DPI 透传、标尺 keyline token 等 | 不阻塞 P4a 验收，留作 P4b/P5 持续打磨参考 | 记录留存 |

### 2.2 Windows 审计（`p4a-l4-windows`，`claude-opus-5-5-medium` `@ 5402c4a`）

检出 **0 P0 / 0 P1 / 10 P2**（初审即 **PASS**）；其中 **7 项高价值 P2** 已在 `29aba8b`（合入 `df92137`）进一步加固：

| ID | 级别 | 问题摘要 | 修复位置与闭环验证 | 状态 |
| --- | --- | --- | --- | --- |
| `P4A-WIN-P2-1` | P2 | `ConfirmRisk` 依赖托盘兜底未先在 UI 复核目标身份/在线/DDC 能力，报错文案与 IPC 断连混淆 | `UIP4DisplayPage.cpp` 在 `ConfirmRisk` 先校验当前快照目标可用性与 DDC 切源能力，给出区分提示 | **已整改** |
| `P4A-WIN-P2-2` | P2 | 试切复用正常切源路径可能触发 Soft KVM 或对端中继 | `TrayProtocol.h`（`SwitchDdcInputByTargetPayload::isTrial`）+ `TrayHost.cpp` + `AppState.cpp`：试切时显式抑制 `MaybeNotifySoftKvmAfterSwitchAway` 与 `SendDdcRelayToPeer` | **已整改** |
| `P4A-WIN-P2-3` | P2 | 画布 `Finish()` 后若托盘未改变快照，提交态提示持续挂起 | `UIP4LayoutPage.cpp` 增加 5s `DispatcherTimer` 超时回刷（析构与 `Shutdown` 撤销 token） | **已整改** |
| `P4A-WIN-P2-5` | P2 | 托盘重连后 `m_overlayThemeSent` 未复位导致浮层回退旧配色 | `App.cpp` 在托盘重连时重置 `m_overlayThemeSent` 并在新壳关闭/析构时发送 `active=0` | **已整改** |
| `P4A-WIN-P2-6` | P2 | `Defer()` 遇空 `dq` 未清 `refreshPending` | `UIP4DisplayPage.cpp` 空队列路径立即重置 `refreshPending = false` | **已整改** |
| `P4A-WIN-P2-8` | P2 | 快捷面板校准按钮点击未二次调用 `CalibrationEntryState::Resolve` | `UIP3QuickPanel.cpp` 点击回调中重新核验 `CalibrationEntryState::Resolve` | **已整改** |
| `P4A-WIN-P2-10` | P2 | `ValidatePortSpec` 与 `MatchesPort` 对 opcode `0x00` 处理不一致 | `UIP4DisplayLayoutModel.h` 统一拒绝 `0x00` 并新增回归断言 | **已整改** |
| `P4A-WIN-P2-4/7/9` | P2 | `App.cpp` 长生命周期宿主回调沿用 P3 模式、`CopyDiagnosticReport` 文本判定与 Windows 测试未入 `.vcxproj` CI 工程 | 非阻塞观察项；待 P5/CI 收口统筹 | 记录留存 |

---

## 3. 红线与合规核查结果

- `core-rs/` 改动行数：**0 行**
- 禁用色 `#0071E3` / `#007AFF` 扫描：**0 命中**
- Emoji 字符扫描（`git diff 0ce1df8..df92137 -- macos/ windows/`）：**0 命中**
- `git diff --check 0ce1df8..df92137`：**0 空白/冲突标记问题**
- `windows/TrayHost.cpp` 禁止头/命令（WinUI/XAML/d3d11/`UIP3*`/`UIBase*`/`cmd.exe`/`netsh.exe`/`schtasks.exe`）：**0 命中**
- `windows/UIP4*` / `UIP3*` 裸 `[this]` 捕获扫描：**0 命中**（全部使用 `[this, alive = m_alive]` 且析构撤销全部 `winrt::event_token`）
- `windows/MonitorSwitch.vcxproj` XML 解析校验与 PCH 配置：**通过**
- 默认零环境变量冷启与 `MIDISPLAY_LEGACY_UI=1` 回退路径：**完整保留，未迁移模块（Batches 3..7）无缝回落旧设置窗**
