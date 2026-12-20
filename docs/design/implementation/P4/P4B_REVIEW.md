# P4b 阶段审校与交付验收记录（M3 `N01–N08` + M4 `K01–K08` + M5 `C01–C04`/`F01–F08`）

- **基线提交**：`794fc26`（`feat/ui-refactor` P4a 落盘基线）
- **被测代码提交**：`bd4a8f7`（`mission/93e6-ui-p4b-link-kvm-transfer`，Wave 1–4 全部合入）
- **改动规模**：`git diff --shortstat 794fc26..bd4a8f7` → **44 files changed, 14,017 insertions(+), 324 deletions(-)**
- **L4 独立只读审计**：双路 `gemini-4-carbon-high`（`--mode plan` detached 只读快照 `@ 6df081b`，因 `3p` 配额处于红区按路由规范采用跨家族异构 Carbon High）分端逐行审计（`p4b-l4-audit-macos` + `p4b-l4-audit-windows`）
- **最终审校结论**：**P0 = 0 / P1 = 0（双端全部 4 P0 + 9 P1 与 5 项 P2 均已在 Wave 4 清零并经回归验证）**；macOS 全量单测、通用架构构建与稳定签名全绿；Windows 纯 C++20 跨平台单测与静态红线全绿（Windows 实机 MSVC/WinUI 3 与双机跨屏/拖拽/防火墙/输入服务手测诚实标注为 `未执行（需实机）`）

---

## 1. 交付范围与 28 项功能 / 14 组件核对

### 1.1 M3 设备发现、信任与连接（`N01–N08`，组件 `Peer-01`–`Peer-03` + D14 前瞻插槽）

| 分组 | 迁移项 | macOS 实现 | Windows 实现 | 核对结果 |
| --- | --- | --- | --- | --- |
| 发现与连接 | `N01`、`N08`（`Peer-01`） | `UIP4LinkKvmTransferModel.swift` + `UIP4LinkKvmTransferComponents.swift` + `UIP4LinkKvmTransferPages.swift`（`.peer`） | `UIP4LinkKvmTransferModel.h` + `UIP4PeerPage.h/.cpp` + `AppState.{h,cpp}` + `TrayHost.cpp` | 局域网扫描、手动 IPv4/IPv6/`%scope`/端口草稿显式提交（macOS 剥离括号并校默认 `49528` 控制端口；Windows 完整透传 `PeerConnectIpPayload::ctrlPort` 至 `ConnectToIp`）；macOS 仅引导本地网络权限、Windows 仅提供防火墙端口放行 4 态（互不假造对端项） |
| 信任与活动对端 | `N02–N05`（`Peer-02`） | `UIP4LinkKvmTransferComponents.swift` + `UITransitionAdapter.swift` + `UIP3QuickPanelView.swift` | `UIP4PeerPage.cpp` + `App.cpp` + `UIP3QuickPanel.cpp` | 入站连接请求固定置顶「设备与连接」（快捷页仅提示+跳转），不抢后台焦点、关窗/切页绝不代用户同意、60s 过期自到达时刻起算并到期自动禁批；活动连接卡保留小字鼠标回报率（`Hz`）与有线/无线/RTT/高延迟提示；**Windows 点击断开明确提示 `PeerUnpair` 真实解绑语义**，绝不包装成临时断开；历史信任严格过滤当前活动对端，移除须点名二次确认；D14 多节点模型 `peers: [PeerSummary]` 支持 $N \ge 2$ 且 `activeAgentSession` 无会话时不渲染 |
| 共享屏接力与避让 | `N06`、`N07`（`Peer-03` + `L09`） | `UIP4LinkKvmTransferComponents.swift` + `UIP4LinkKvmTransferPages.swift` | `UIP4PeerPage.cpp` + `UIP3ControlCenterWindow.cpp` | 共享显示器卡清晰区分本机/异机占用/拉回中/中继不可用/失败，无中继说明物理切回；严格区分异机占用自动避让、手动软断开与亮度归零三态；提供 `L09` 一键跳「排列与校准」并保留返回来源上下文 |

### 1.2 M4 跨屏键鼠共享与紧急收回（`K01–K08`，组件 `Peer-04`–`Peer-07`）

| 分组 | 迁移项 | macOS 实现 | Windows 实现 | 核对结果 |
| --- | --- | --- | --- | --- |
| 对称会话与状态 | `K01`、`K03`（`Peer-04`） | `UIP4LinkKvmTransferModel.swift` + `UIP4LinkKvmTransferComponents.swift` + `UIP3QuickPanelView.swift` + `UIP3ContextMenuView.swift` | `UIP4LinkKvmTransferModel.h` + `UIP4KvmPage.cpp` + `UIP3QuickPanel.cpp` + `UIP3ContextMenu.cpp` + `App.cpp` | 严格独立五态机（`noPeer` / `disabled` / `open` / `lockedCurrentScreen` / `reclaimed`），严禁合并为单布尔；锁定仅在已开启态可用；断连/换机不自动开启；对称无主从语义；引擎与 UI 紧急收回双向同步进入 `reclaimed` 并提供恢复入口 |
| 快捷键、映射与跟随 | `K02`、`K04`、`K05`（`Peer-05`） | `UIP4LinkKvmTransferComponents.swift` + `UITransitionAdapter.swift` + `UIP3ControlCenterWindow.swift` | `UIP4KvmPage.cpp` + `UIP3ControlCenterWindow.cpp` | `Base-08` 快捷键录制（Mac 默认 `Control+Command+K` / Win 默认 `Ctrl+Alt+K`），录制期暂停正常拦截、校验保留键与热键冲突、支持取消/恢复默认、离页/关窗自动取消录制；`K04` 按键映射表 100% 只读展示（同构直通 vs 跨系统映射）；`K05` 切源跟随焦点独立于 `D08` 多屏同步切源 |
| 权限/服务与安全边界 | `K06`、`K07`、`K08`（`Peer-06`/`Peer-07`） | `UIP4LinkKvmTransferComponents.swift` + `CursorPortalOverlay.swift` | `UIP4KvmPage.cpp` + `CursorPortalOverlay.h/.cpp` + `TrayHost.cpp` | `K06` macOS 辅助功能/设备控制和数据访问诊断与配对解耦（单机未配对显示按需待命、重检不重复弹窗），Windows `MiDisplayInputService` 8 态诊断与启停/更新修复入口解耦；`K07` **800ms 内三次独立 `Esc`（长按重复不误触）在快捷键录制期间绝不截断**，单次 `Esc` 仅取消录制保旧值不关窗；`K08` `CursorPortalOverlay` 仅只读消费主题色板，点击穿透/非激活/净空几何 0 改动 |

### 1.3 M5 剪贴板共享与文件传输（`C01–C04`、`F01–F08`，组件 `File-01`–`File-07`）

| 分组 | 迁移项 | macOS 实现 | Windows 实现 | 核对结果 |
| --- | --- | --- | --- | --- |
| 单开关与待粘贴 | `C01–C04`（`File-01`/`File-02`） | `UIP4LinkKvmTransferPages.swift`（`.clip`/`.files`）+ `UIP3QuickPanelView.swift` | `UIP4ClipFilesPage.h/.cpp` + `UIP3QuickPanel.cpp` | 单一 `C01` 开关语义（快协/剪贴板页可切，文件页只读状态 + 跳往剪贴板页，不私拆双开关）；不保留剪贴板历史；待粘贴文件索引无索引隐藏，支持「粘贴至默认目录」与「清除索引」，清除索引绝不触发收文件、绝不取消在途任务 |
| 接收目录与拖拽 | `F01–F03`（`File-03`/`File-04`） | `UIP4LinkKvmTransferComponents.swift` + `UIP4LinkKvmTransferPages.swift` | `UIP4ClipFilesPage.cpp` | 系统目录选择器（取消选择不改配置）、完整路径查看、访达/资源管理器打开、回退默认目录落点说明、双向跨机拖拽独立通道说明（不覆写普通剪贴板） |
| 并行队列、防串台与胶囊 | `F04–F08`（`File-05`/`File-06`/`File-07`） | `UIP4LinkKvmTransferModel.swift` + `UITransitionAdapter.swift` + `TransferCapsuleView.swift` | `UIP4LinkKvmTransferModel.h` + `UIP4ClipFilesPage.cpp` + `TransferCapsuleHud.h/.cpp` + `App.cpp` | 按稳定身份（`transferId`/`slotId` + `peerHostId` + `hostGeneration`）经 `TransferActionGuard` 校验，**主机切换或槽位复用 100% 拦截旧任务指令绝不串台**；Windows 胶囊增加 `WM_LBUTTONDOWN` 按下身份锁定防重排误操作；100% 字节 `.verifying` 阶段禁暂停且不提前开放定位；仅剩暂停任务不显持续传输；关闭浮窗不停止后台任务、关闭提示不删除文件；`Base-11` 进度条双端强制纯平面无阴影 |

---

## 2. L4 独立只读审计检出项与闭环清单

### 2.1 macOS 审计（`p4b-l4-audit-macos`，`gemini-4-carbon-high` `@ 6df081b`）

初审检出 **2 P0 / 5 P1 / 3 P2**；全部 **2 P0 + 5 P1 + 2 项关键 P2** 已在 Wave 4（`96a1cb7`，合入 `bd4a8f7`）彻底清零并补齐回归单测：

| ID | 级别 | 问题摘要 | 修复位置与闭环验证 | 状态 |
| --- | --- | --- | --- | --- |
| `P4B-MAC-P0-01` | P0 | 快捷键录制期首击 `Esc` 立即卸载本地监听导致 800ms 3×Esc 断链；隐藏复用关窗残留监听且 `.idle` 态允许提交 | `UIP4LinkKvmTransferModel.swift` 限制 `.idle` 拒绝提交；`UIP4KvmHotkeyEventMonitor` 首击非重复 `Esc` 取消录制后转入最长 800ms 仅观察裸 `Esc` 尾窗（非 `Esc` 零拦截），满 3 次显式调用 `reclaimKvmFromUI()` 并停止；`onStopKvmHotkeyMonitor` 挂接 `cancelKvmHotkeyRecording()` 与 `windowWillClose` | **已清零** |
| `P4B-MAC-P0-02` | P0 | 传输胶囊绕过 `TransferActionGuard`；16ms 节流窗口内先升代次后绑任务导致旧任务误贴新主机标签 | `TransferCapsuleController` 新增 `onTransferActionOverride` 统一路由至 `performTransferAction`（拦截绝不回落旧直调）；`UITransitionAdapter` 新增 `pinExistingTransfersToCurrentHostBeforeChange()` 在切机升代次前锁定存量任务归属 | **已清零** |
| `P4B-MAC-P1-01` | P1 | `MIDISPLAY_UI_BATCHES=7` 快捷页/右键/浮层按位回退不完整，Adapter 释放后胶囊闭包悬空 | 快捷页协同 Tab、右键菜单与 `syncOverlayThemes()` 分别按 `isPeerPageEnabled`/`isKvmPageEnabled`/`isClipFilesEnabled` 分块门控；`onOpenFilesPageOverride` 改为 `(() -> Bool)?` 并在停用/销毁时复位静态浮层注入 | **已清零** |
| `P4B-MAC-P1-02` | P1 | 新版传输胶囊在 100% 字节 `.verifying` 校验期仍显 100% 并保留暂停钮 | `TransferCapsuleView.swift` 识别 `isVerifying` 显示「校验中」/「正在校验完整性并落盘…」并隐藏暂停钮，未达 `.completed` 绝不开放定位 | **已清零** |
| `P4B-MAC-P1-03` | P1 | 单机未配对时已授辅助功能仍误报 EventTap 故障 | `MacInputPermissionDiagnostic` 新增 `isTapExpected: Bool = true` 与 `.standby` 按需待命态；Adapter 传入 `pairedPeer != nil \|\| screenCalibration.isActive` 并补单测 | **已清零** |
| `P4B-MAC-P1-04` | P1 | 手动连接 `[IPv6]` / `IPv4:port` 原样透传 `connectToManualIP` 被底层拒绝 | `ManualConnectValidator.extractHostAndPort` 剥离方括号并拆出端口，默认 `49528` 透传裸 host，非 `49528` 行内明确提示 | **已清零** |
| `P4B-MAC-P1-05` | P1 | 四路重复订阅 + `synchronize()` 无条件触发 `@Published` 写入导致高频重绘 | 合并为单一 `Publishers.Merge4` + 16ms throttle，且 `brightnessFlow` / `transferActionGuard` 仅值变化时回写 `@Published` | **已清零** |
| `P4B-MAC-P2-02/03` | P2 | `sourceReturnRoute` 回跳后未清零、软断开措辞需对齐 `peerLink.unpair()` | `96a1cb7` 同步清零回跳来源路由并校准文案 | **已整改** |
| `P4B-MAC-P2-01` | P2 | 控制中心 `.peer` 前台可见时未抑制旧右上角入站浮窗（需改旧文件 `PeerLinkController.swift`） | 为保持旧后端最小侵入，留作 P5 全面切默认后收口 | 记录留存 |

### 2.2 Windows 审计（`p4b-l4-audit-windows`，`gemini-4-carbon-high` `@ 6df081b`）

初审检出 **2 P0 / 4 P1 / 3 P2**；全部 **2 P0 + 4 P1 + 3 P2** 已在 Wave 4（`693bc79`，合入 `bd4a8f7`）彻底清零并补齐 C++20 单测：

| ID | 级别 | 问题摘要 | 修复位置与闭环验证 | 状态 |
| --- | --- | --- | --- | --- |
| `P4B-WIN-P0-01` | P0 | MSVC C2039 硬编译错误：`EnsureP3ContextMenu()` 向 `UIP3ContextMenu::Callbacks` 赋值不存在的传输回调字段 | `windows/App.cpp` 删除误粘贴赋值并逐字段复查全部 `Callbacks` 结构体绑定 | **已清零** |
| `P4B-WIN-P0-02` | P0 | `TransferCapsuleHud` 绕过 `TransferActionGuard`、缺 `WM_LBUTTONDOWN` 按下身份锁定、Preparing/Verifying 渲染暂停钮且允许 `slotId==0` 通配投递 | `TransferCapsuleHud.{h,cpp}` 与 `App.cpp`：注入 `(peerHostId, hostGeneration)`，Batch 5 下禁 `slotId==0` 通配，增加 `WM_LBUTTONDOWN`/`WM_LBUTTONUP` 身份一致性锁定，Preparing/100% Verifying 禁暂停钮并显校验中，全部 5 类回调统一走 `PerformGuardedTransferAction` 并补 C++20 布局单测 | **已清零** |
| `P4B-WIN-P1-01` | P1 | `N01` 手动连接自定义 `:port` 在 `TrayHost.cpp` 调 `ConnectPeerByIp` 时被静默丢弃 | `AppState.{h,cpp}` 扩展 `ConnectPeerByIp(ip, ctrlPort = kTcpControlPort)` 透传至 `m_peerLink->ConnectToIp(ip, ctrlPort)`；`TrayHost.cpp` 传入 `payload.ctrlPort` | **已清零** |
| `P4B-WIN-P1-02` | P1 | 控制中心 `PreviewKeyDown` 第 1/2 次 `Esc` 提前隐藏窗口、未放行聚焦 `TextBox`、`KvmSessionMode::Reclaimed` 未透出 | `App.{h,cpp}` 无协议改字节同步追踪引擎/UI 紧急收回态透传至 `UIP3ContextMenu`/`UIP3QuickPanel`/`UIP4KvmPage`；`PreviewKeyDown` 放行非录制态 `TextBox`/`PasswordBox` 焦点 `Esc`，KVM 活跃与录制态保护 800ms 3×Esc 连按 | **已清零** |
| `P4B-WIN-P1-03` | P1 | `N02` 入站信任请求 60s 过期计时延迟至首次打开 `Page::Peer` 才起算，且到期不自动刷新 | `App.{h,cpp}` 首次收到 `hasPendingTrust` 即记录权威单调时间戳传入 `UIP4PeerPage`，后者用一次性 `DispatcherQueueTimer`（`[this, alive = m_alive]` + 析构 revoke）到期自动置灰禁用批准 | **已清零** |
| `P4B-WIN-P1-04` | P1 | `TransferCapsuleHud` 溢出汇总栏在 `PausedOnly`/`Finished` 仍硬编码显示「传输中」 | `TransferCapsuleHud.cpp` 区分进行中/已暂停/已结束精准文案 | **已清零** |
| `P4B-WIN-P2-01/02/03` | P2 | `CursorPortalOverlay` 令牌改用 Jade 正信号色并增 `themeEpoch` 缓存失效、`WM_NCDESTROY` 同步销毁 `m_transferCapsule`、`UIP4PeerPage` 闭合中继失败态 | `693bc79` 全部 3 项整改落地 | **已整改** |

---

## 3. 红线与合规核查结果

- `core-rs/` 改动行数：**0 行**
- `windows/service/MiDisplayInputService.vcxproj` 改动行数：**0 行**
- `windows/TrayProtocol.h` 改动行数：**0 行**
- 禁用色 `#0071E3` / `#007AFF` 扫描：**0 命中**
- `git diff --check 794fc26..bd4a8f7`：**0 空白/冲突标记问题**
- `windows/TrayHost.cpp` 禁止头/外部进程（WinUI/XAML/d3d11/`UIP*`/`cmd.exe`/`netsh.exe`/`schtasks.exe`）：**0 命中**
- Windows WinUI 文件裸 `[this]` 捕获扫描：**0 命中**（全部使用 `[this, alive = m_alive]` 并析构撤销 `winrt::event_token`）
- `windows/MonitorSwitch.vcxproj` XML 校验（`xmllint --noout`）：**通过**（全部新增 4 `.h` + 3 `.cpp` 已显式登记）
- 默认零环境变量冷启、`MIDISPLAY_LEGACY_UI=1` 最高优先级熔断与 `MIDISPLAY_UI_BATCHES=7/11/31/43` 按位回退：**全部通过**
