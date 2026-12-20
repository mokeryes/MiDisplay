# P4 全量迁移核对清单（100/100 原有业务功能 + 63/63 组件白名单）

- **汇总基线**：`f7a382e`（`mission/372b-ui-p4c-audio-settings`，覆盖 P2 + P3 + P4a + P4b + P4c，默认 `MIDISPLAY_UI_NEW=1` 激活 `batches = 255`，全部 15 个可独立寻址目标页已迁移，保留 `MIDISPLAY_LEGACY_UI=1` 与 `MIDISPLAY_UI_BATCHES` 按位回退）
- **诚实标注约定**：
  - `自动化通过（Mac + C++20）｜实机未执行`：macOS Core/App 构建与单测 + Windows 纯 C++20 模型/状态机单测均已在本机实跑通过；Windows MSVC/WinUI 3 编译运行与双端物理硬件/GUI 手测标注为实机未执行。
  - `自动化通过（Mac）｜Win 不适用（平台专属）｜实机未执行` / `自动化通过（C++20）｜Mac 不适用（平台专属）｜实机未执行`：按 `UI_MIGRATION.md` 与 `COMPONENTS.md` 平台边界仅在适用端实现并在对端隐藏。

---

## 一、100 项原有业务功能逐行核对表

### Group E — 应用入口与窗口（`E01–E10`，10 项 · M0 / P3）

| 编号 | 功能项 | 原有来源 | 新界面目标入口与组件 | 迁移实现与状态 | 测试状态 |
| --- | --- | --- | --- | --- | --- |
| `E01` | 呼出与收起 | `MenuBarController` / `TrayHost` | 快捷面板外壳（`Shell-01`） | 双端落地，重复点击/切窗防闪开闪关 | 自动化通过（Mac + C++20）｜实机未执行 |
| `E02` | 右键菜单 | `MenuBarController` / `ContextMenuWindow` | 右键菜单（`Shell-02`） | 双端落地，刷新/设置/协同/校准/退出直达 | 自动化通过（Mac + C++20）｜实机未执行 |
| `E03` | 常驻状态 | `MenuBarIcon` / `TrayHost` | 系统图标状态投影（`Shell-02`） | 双端落地，传输与跨屏优先级一致，暂停不误报运行 | 自动化通过（Mac + C++20）｜实机未执行 |
| `E04` | 独立主窗口与应用菜单 | `MonitorSwitchApp` / `MainWindowController` | 主窗口与菜单（`Shell-01`/`Shell-03`） | macOS 落地，无外接屏 Dock 重开路由至控制中心 `.display`（P4c 补齐） | 自动化通过（Mac）｜Win 不适用（平台专属）｜实机未执行 |
| `E05` | 主面板头部 | `PanelContent` / `MainWindow` | 快捷面板顶栏（`Shell-01`） | 双端落地，刷新保选、链路状态可见 | 自动化通过（Mac + C++20）｜实机未执行 |
| `E06` | 无外接屏 | `PanelContent` / `SettingsView` | 快屏、显示器控制（`Shell-01`/`Display-02`） | 双端落地，有内置屏可调支持的亮度 | 自动化通过（Mac + C++20）｜实机未执行 |
| `E07` | 面板模块开关 | 右键菜单 / `Config` | 右键菜单、外观与主题（`Shell-02`/`Shell-07`） | 双端落地，沿用旧偏好，隐藏不重置设备 | 自动化通过（Mac + C++20）｜实机未执行 |
| `E08` | 设置导航 | `SettingsView` / `SettingsWindow` | 控制中心侧栏 7 组 15 目标（`Shell-03`/`Shell-04`） | 双端 15 目标全部迁移，含历史前进/后退与未提交/录制取消 | 自动化通过（Mac + C++20）｜实机未执行 |
| `E09` | 面板尺寸与定位 | `MenuBarPanelPlacement` / `MainWindow` | 快捷面板外壳（`Shell-01`） | 双端落地，展开混音/任务列表可滚动到底部 | 自动化通过（Mac + C++20）｜实机未执行 |
| `E10` | 退出和恢复 | `MonitorSwitchApp` / `TrayHost` | 右键菜单、面板尾部（`Shell-02`/`System-04`） | 双端保留退出恢复软断开屏与遮罩清理链路 | 自动化通过（Mac + C++20）｜实机未执行 |

### Group D — 屏幕控制与连接（`D01–D27`，27 项 · M1 / P4a）

| 编号 | 功能项 | 原有来源 | 新界面目标入口与组件 | 迁移实现与状态 | 测试状态 |
| --- | --- | --- | --- | --- | --- |
| `D01` | 选择显示器 | `PanelContent` / `MainWindow` | 快屏、显示器控制（`Display-01`） | 双端按稳定身份选择，拔插不误调他屏 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D02` | 内置屏亮度 | `BuiltinDisplayServicesDriver` / `SystemDisplay` | 快屏、显示器控制（`Display-02`） | 双端区分只读配置与 `0..100` 可调亮度 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D03` | 外接亮度与背光 | `MonitorController` / `AppState` | 快屏、显示器控制（`Display-02`） | 双端落地，`1..100` 下限 + 未知读数 `.unknown`（N3） | 自动化通过（Mac + C++20）｜实机未执行 |
| `D04` | 对比度 | `ExternalDisplayController` / `AppState` | 快屏、显示器控制（`Display-02`） | 双端不支持即隐藏，切屏不串值 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D05` | 显示器音量与静音 | `PanelContent` / `MainWindow` | 快屏、显示器控制（`Display-02` ↔ `Audio-01`） | 双端接入 `AudioDeckVisibilityPolicy`，`A01` 隐藏时实时恢复 `D05`（P4c 闭环） | 自动化通过（Mac + C++20）｜实机未执行 |
| `D06` | 画面与精密控光 | `PanelContent` / `MainWindow` | 快屏、显示器控制（`Display-04`） | 双端按机型/在线/HDR 门控 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D07` | 智能屏切源 | `MonitorController` / `AppState` | 快屏、显示器控制（`Display-03`） | 双端落地，等设备回报并标明失败来源 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D08` | 多屏同步切源 | `PanelContent` / `MainWindow` | 快屏、显示器控制（`Display-03`） | 双端落地，单屏禁用且与 `K05` 独立 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D09` | 普通屏切源 | `ExternalDisplayController` / `AppState` | 快屏、显示器控制、设备（`Display-03`） | 双端区分单向切出与可接力返回（关联 `N06`） | 自动化通过（Mac + C++20）｜实机未执行 |
| `D10` | 屏幕软断开与恢复 | `DisplayPower` / `SystemDisplay` | 快屏、显示器控制（`Display-05`） | 双端区分软断开/亮度归零/切源，保留最后活动屏保护 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D11` | 显示拓扑重建 | `TopologyRebuildEngine` | 快屏、显示器控制（`Display-05`） | macOS 专属落地，重建中防重复触发 | 自动化通过（Mac）｜Win 不适用（平台专属）｜实机未执行 |
| `D12` | 屏幕保护与恢复 | `DisplayPower` / `WakeTopologyFreezeGate` | 后台生命周期 + 状态展示（`Display-05`） | 双端保留真实拓扑驱动刷新 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D13` | 物理屏对应关系 | `SettingsView` / `SettingsWindow` | 显示器控制、快屏（`Display-05`） | 双端区分配置互换与拖动排列 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D14` | 屏幕目录与详情 | `SettingsView` / `SettingsWindow` | 显示器控制（`Display-06`） | 双端标识主屏/不可配置设备，保留历史配置 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D15` | 命名与离线配置 | `SettingsView` / `SettingsWindow` | 显示器控制（`Display-06`） | 双端区隔删除配置、解绑 IP 与暂时离线 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D16` | 局域网扫描 | `LanScanner` / `SettingsWindow` | 显示器控制 / 无线显示器（`Display-07`） | 双端区分扫描中/无结果/已绑定/待分配 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D17` | 绑定与解绑 | `SettingsView` / `SettingsWindow` | 显示器控制 / 无线显示器（`Display-07`） | 双端拒绝不适目标，解绑地址回池 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D18` | 无线 ADB | `Adb` / `SettingsWindow` | 显示器控制 / 连接（`Display-08`） | 双端支持失败改址重试与修复入口 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D19` | 蓝牙自动部署 | `BleProvisioner` / `SettingsWindow` | 显示器控制 / 蓝牙（`Display-08`） | 双端区分缺地址/部署中/独立 BLE | 自动化通过（Mac + C++20）｜实机未执行 |
| `D20` | 蓝牙手动配对 | `BleClient` / `SettingsWindow` | 显示器控制 / 蓝牙（`Display-08`） | 双端保留手动入口且日志/预览脱敏 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D21` | 连接状态与修复 | `PanelContent` / `MainWindow` | 快屏、显示器控制 / 连接（`Display-08`） | 双端异常直达受影响设备，修复清提示 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D22` | 外部链接配置 | `MonitorSwitchApp` URL Scheme | 独立确认框 → 显示器控制（`Display-08`） | macOS 专属落地，含 `requestId` 防替换与安全校验（D24） | 自动化通过（Mac）｜Win 不适用（平台专属）｜实机未执行 |
| `D23` | 硬件能力检测 | `DdcDriverMac` / `SystemDisplay` | 显示器控制 / 高级（`Display-11`） | 双端未知能力绝不显示为已支持 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D24` | 软件调光 | `AlphaDimmingOverlay` / `SoftwareGammaDimmer` | 显示器控制 / 高级、快屏（`Display-11`） | 双端快屏与详情同步，恢复硬件清遮罩 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D25` | 自定义输入端口 | `ExternalDisplaySettingsDetailView` / `SettingsWindow` | 显示器控制 / 信号源（`Display-09`） | 双端名称与编码同步保存 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D26` | 安全端口学习 | `ExternalDisplaySettingsDetailView` / `SettingsWindow` | 显示器控制 / 信号源（`Display-10`） | 双端 G01 单屏安全试切（Win `SwitchDdcInputByTargetId=6`），取消零命令 | 自动化通过（Mac + C++20）｜实机未执行 |
| `D27` | 兼容性报告 | `DiagnosticReportBuilder` | 显示器控制 / 高级、诊断与日志独立卡（`Display-11`） | 双端与 `S11` 日志严格分立，脱敏导出/复制（P4c 复核） | 自动化通过（Mac + C++20）｜实机未执行 |

### Group L — 排列、识别与实屏校准（`L01–L09`，9 项 · M2 / P4a）

| 编号 | 功能项 | 原有来源 | 新界面目标入口与组件 | 迁移实现与状态 | 测试状态 |
| --- | --- | --- | --- | --- | --- |
| `L01` | 等比画布 | `PeerSettingsView` / `SettingsWindow` | 排列与校准（`Layout-01`） | 双端落地，覆盖单机/跨机/无活跃屏/竖屏 | 自动化通过（Mac + C++20）｜实机未执行 |
| `L02` | 拖动粗排 | `PeerSettingsView` / `SettingsWindow` | 排列与校准（`Layout-01`） | 双端落地，负坐标/混合 DPI/松手提交/`Esc` 取消草稿 | 自动化通过（Mac + C++20）｜实机未执行 |
| `L03` | 物理尺寸修正 | `DisplayWorkspaceStore` / `SettingsWindow` | 显示器控制 / 尺寸、排列与校准（`Layout-02`） | 双端联动刷新画布比例与接缝 | 自动化通过（Mac + C++20）｜实机未执行 |
| `L04` | 按物理尺寸跨屏 | `LocalSeamWarpEngine` / `SettingsWindow` | 排列与校准（`Layout-04`） | 双端独立于 KVM 开关 | 自动化通过（Mac + C++20）｜实机未执行 |
| `L05` | 屏幕识别 | `DisplayIdentifierOverlay` / `VolumeHud` | 排列、显示器控制 → 识别卡（`Layout-03`） | 双端逐屏定位、只读消费主题色板 | 自动化通过（Mac + C++20）｜实机未执行 |
| `L06` | 校准入口 | `ScreenCalibrationController` / `SettingsWindow` | 排列、快屏、右键菜单（`Layout-04`） | 双端单屏提示、跨机屏数与对端校准态区分 | 自动化通过（Mac + C++20）｜实机未执行 |
| `L07` | 实屏标尺 | `ScreenCalibrationOverlay` | 实屏校准层（`Layout-05`） | 双端只读着色，物理毫米坐标与热区 0 改动 | 自动化通过（Mac + C++20）｜实机未执行 |
| `L08` | 校准退出与中断 | `ScreenCalibrationController` | 实屏校准层（`Layout-05`） | 双端区分完成/`Esc` 结束/断链恢复，不误称全量撤销 | 自动化通过（Mac + C++20）｜实机未执行 |
| `L09` | 协同页返回排列 | `PeerSettingsView` / `SettingsWindow` | 设备与连接 → 排列与校准（`Layout-04`） | 双端复用同一画布并保留返回来源上下文 | 自动化通过（Mac + C++20）｜实机未执行 |

### Group N — 多机连接与共享显示器（`N01–N08`，8 项 · M3 / P4b）

| 编号 | 功能项 | 原有来源 | 新界面目标入口与组件 | 迁移实现与状态 | 测试状态 |
| --- | --- | --- | --- | --- | --- |
| `N01` | 发现与手动连接 | `PeerLinkController` / `SettingsWindow` | 设备与连接（`Peer-01`） | 双端扫描 + 手动 IPv4/IPv6/端口显式提交 | 自动化通过（Mac + C++20）｜实机未执行 |
| `N02` | 接收连接请求 | `PeerLinkController` / `SettingsWindow` | 设备与连接置顶请求卡（`Peer-02`） | 双端 60s 到期自动禁批，关窗切页绝不代同意 | 自动化通过（Mac + C++20）｜实机未执行 |
| `N03` | 当前连接 | `PeerSettingsView` / `SettingsWindow` | 快协、设备与连接（`Peer-02`） | 双端含回报率 Hz/介质/RTT/D14 多节点插槽；Win 明示 `PeerUnpair` | 自动化通过（Mac + C++20）｜实机未执行 |
| `N04` | 信任记录 | `PeerIdentityStore` / `SettingsWindow` | 设备与连接 / 已信任（`Peer-02`） | 双端过滤当前活动对端，移除须点名二次确认 | 自动化通过（Mac + C++20）｜实机未执行 |
| `N05` | 自动重连与链路回退 | `PeerConnection` / `PeerLinkEngine` | 后台 + 设备/快协状态（`Peer-02`） | 双端状态真实同步，断网不显可控制 | 自动化通过（Mac + C++20）｜实机未执行 |
| `N06` | 共享屏接力切回 | `PeerSettingsView` / `SettingsWindow` | 快屏、设备与连接 / 共享屏（`Peer-03`） | 双端区分本机/异机/拉回中/无中继/失败 | 自动化通过（Mac + C++20）｜实机未执行 |
| `N07` | 异机占用避让 | `OffHostDisconnectPolicy` | 后台 + 显示/排列/设备（`Peer-03`） | 双端与手动软断开、亮度归零三态严格分立 | 自动化通过（Mac + C++20）｜实机未执行 |
| `N08` | 防火墙配置 | `FirewallHelper` / `SettingsWindow` | 设备与连接、系统权限（`Peer-01`/`System-01`） | Windows 专属落地，4 态放行且与 `Page::Permissions` 同源 | 自动化通过（C++20）｜Mac 不适用（平台专属）｜实机未执行 |

### Group K — 键鼠共享与跨屏反馈（`K01–K08`，8 项 · M4 / P4b）

| 编号 | 功能项 | 原有来源 | 新界面目标入口与组件 | 迁移实现与状态 | 测试状态 |
| --- | --- | --- | --- | --- | --- |
| `K01` | 跨屏会话控制 | `SoftKvmController` / `MainWindow` | 快协、右键菜单、键鼠共享（`Peer-04`） | 双端独立五态机（含 `Reclaimed`），对称无主从 | 自动化通过（Mac + C++20）｜实机未执行 |
| `K02` | 快捷键录制 | `PeerSettingsView` / `SettingsWindow` | 键鼠共享 + 快捷键页跳链（`Peer-05`） | 双端 `Base-08` 录制，暂停拦截/冲突校验/离页取消 | 自动化通过（Mac + C++20）｜实机未执行 |
| `K03` | 共享输入与边缘穿越 | `SoftKvmStateMachine` | 后台 + 快协状态（`Peer-04`） | 双端底层输入与断链收回零退化 | 自动化通过（Mac + C++20）｜实机未执行 |
| `K04` | 按键映射说明 | `HidKeyMap` / `PeerSettingsView` | 键鼠共享（`Peer-05`） | 双端 100% 只读展示同构/跨系统映射 | 自动化通过（Mac + C++20）｜实机未执行 |
| `K05` | 切源跟随焦点 | `SoftKvmController` / `SettingsWindow` | 键鼠共享、共享显示器（`Peer-05`） | 双端与 `D08` 多屏同步切源完全独立 | 自动化通过（Mac + C++20）｜实机未执行 |
| `K06` | 权限与高权限输入 | `PermissionManager` / `InputServiceClient` | 键鼠共享、系统权限（`Peer-06`/`System-01`） | Mac 辅助功能待命/授权；Win `MiDisplayInputService` 8 态同源共享 | 自动化通过（Mac + C++20）｜实机未执行 |
| `K07` | 紧急收回 | `SoftKvmController` / `TrayHost` | 全局输入 + 状态提示（`Peer-06`） | 双端 800ms 三连独立 `Esc` 录制期绝不截断（含 Mac 尾窗） | 自动化通过（Mac + C++20）｜实机未执行 |
| `K08` | 跨屏视觉反馈 | `CursorPortalOverlay` | 光标与边缘辉光浮层（`Peer-07`） | 双端只读消费主题色板，点击穿透与几何 0 改动 | 自动化通过（Mac + C++20）｜实机未执行 |

### Group C — 剪贴板（`C01–C04`，4 项 · M5 / P4b）

| 编号 | 功能项 | 原有来源 | 新界面目标入口与组件 | 迁移实现与状态 | 测试状态 |
| --- | --- | --- | --- | --- | --- |
| `C01` | 共用开关 | `ClipboardSyncController` / `SettingsWindow` | 快协、剪贴板共享、文件传输只读+跳转（`File-01`） | 双端保持单一开关语义，不私拆双开关 | 自动化通过（Mac + C++20）｜实机未执行 |
| `C02` | 文字与图片 | `ClipboardSyncEngine` | 后台 + 剪贴板共享（`File-01`） | 双端不留剪贴板历史，底层防回传零退化 | 自动化通过（Mac + C++20）｜实机未执行 |
| `C03` | 文件与文件夹索引 | `ClipboardSyncEngine` | 快协、剪贴板 → 文件传输（`File-02`） | 双端区隔待粘贴索引与传输任务，清除索引不取消任务 | 自动化通过（Mac + C++20）｜实机未执行 |
| `C04` | 待粘贴操作 | `PanelContent` / `MainWindow` | 快协、文件传输（`File-02`） | 双端无索引即隐藏，粘贴目录与 `F01` 同源 | 自动化通过（Mac + C++20）｜实机未执行 |

### Group F — 文件传输（`F01–F08`，8 项 · M5 / P4b）

| 编号 | 功能项 | 原有来源 | 新界面目标入口与组件 | 迁移实现与状态 | 测试状态 |
| --- | --- | --- | --- | --- | --- |
| `F01` | 接收目录 | `PeerSettingsView` / `SettingsWindow` | 文件传输 / 接收位置（`File-03`） | 双端系统目录选择器，取消不改配置 | 自动化通过（Mac + C++20）｜实机未执行 |
| `F02` | 落点解析与回退 | `PasteTargetResolver` / `FileStreamEngine` | 文件传输、完成提示（`File-03`） | 双端明确实际落点与回退默认目录说明 | 自动化通过（Mac + C++20）｜实机未执行 |
| `F03` | 跨机拖拽 | `MacDragSessionMonitor` / `AppState` | 拖拽反馈 → 文件传输（`File-04`） | 双端独立通道说明，不覆写普通剪贴板 | 自动化通过（Mac + C++20）｜实机未执行 |
| `F04` | 并行任务列表 | `TransferProgressModel` / `MainWindow` | 快协、文件传输 / 当前任务（`File-05`） | 双端多任务并行、未知大小、仅暂停汇总准确标注 | 自动化通过（Mac + C++20）｜实机未执行 |
| `F05` | 任务操作 | `TransferCapsuleView` / `TransferCapsuleHud` | 快协、文件传输、传输浮窗（`File-05`/`File-07`） | 双端 `TransferActionGuard` 按稳定身份防换机/复用串台（D26） | 自动化通过（Mac + C++20）｜实机未执行 |
| `F06` | 落盘与失败 | `FileStreamEngine` | 后台 + 文件传输结果（`File-06`） | 双端 `.verifying` 禁暂停且不提前开放定位，失败清临时文件 | 自动化通过（Mac + C++20）｜实机未执行 |
| `F07` | 结果定位 | `TransferCapsuleView` / `TransferCapsuleHud` | 文件传输、传输浮窗（`File-06`） | 双端区分发送/接收动作，关提示不删文件 | 自动化通过（Mac + C++20）｜实机未执行 |
| `F08` | 传输胶囊 | `TransferCapsuleView` / `TransferCapsuleHud` | 传输浮窗 → 文件传输（`File-07`） | 双端只读主题着色（`Base-11` 纯平面），关浮窗不停后台，Win 按下锁定身份 | 自动化通过（Mac + C++20）｜实机未执行 |

### Group A — 音频路由、混音与设备（`A01–A15`，15 项 · M6 / P4c）

| 编号 | 功能项 | 原有来源 | 新界面目标入口与组件 | 迁移实现与状态 | 测试状态 |
| --- | --- | --- | --- | --- | --- |
| `A01` | 音频卡显隐 | `AudioSettingsPaneView` / `SettingsWindow` | 快音、输入与输出、右键菜单、主题（`Audio-01`） | 双端落地；隐藏不停止音频，快屏与 `.display` 实时恢复 `D05` 硬件音量 | 自动化通过（Mac + C++20）｜实机未执行 |
| `A02` | 视图偏好 | `AudioSettingsPaneView` / `SettingsWindow` | 快音、音频路由（`Audio-02`） | 双端磁带/矩阵/转盘切换独立于全局主题，零音频写命令 | 自动化通过（Mac + C++20）｜实机未执行 |
| `A03` | 折叠摘要 | `AudioMixerDeckView` / `AudioMixerDeckControl` | 快音、输入与输出（`Audio-01`） | 双端主音量禁滚轮，覆盖无设备/单路/多路/静音；Mac 补齐键盘/VoiceOver | 自动化通过（Mac + C++20）｜实机未执行 |
| `A04` | 在线设备快捷列表 | `AudioMixerDeckView` / `AudioMixerDeckControl` | 快音、输入与输出（`Audio-01`） | 双端稳定身份寻址，同名设备自动附归属主机名消歧 | 自动化通过（Mac + C++20）｜实机未执行 |
| `A05` | 场景磁带 | `AudioRouterTapeView` / `AudioMixerDeckControl` | 快音、音频路由（`Audio-04`） | 双端翻面仅改所选输出音源，「完成」不重写路由，耳机断连精准标注 | 自动化通过（Mac + C++20）｜实机未执行 |
| `A06` | 触点矩阵 | `AudioRouterMatrixView` / `AudioMixerDeckControl` | 快音、音频路由（`Audio-05`） | 双端 4 态（含确认中防连击）、双端名+状态读屏标签、按 `(hostId, outputEndpointId)` 派发 | 自动化通过（Mac + C++20）｜实机未执行 |
| `A07` | 监听转盘 | `AudioRouterDialView` / `AudioMixerDeckControl` | 快音、音频路由（`Audio-06`） | 双端 G10 窗口独立实例、增量角累加防跳变、`±1%` 微调、禁滚轮、旋转/失焦绝不误静音 | 自动化通过（Mac + C++20）｜实机未执行 |
| `A08` | 主机音源 | `AudioMixerDeckView` / `AudioMixerDeckControl` | 快音、音频路由（`Audio-03`） | 双端 4pt/DIP 横拖不误静音、捕获丢失不补静音、拖拽延后重建、调单主机不影响他机 | 自动化通过（Mac + C++20）｜实机未执行 |
| `A09` | 输出设备与有效读数 | `AudioMixerDeckView` / `AudioMixerDeckControl` | 快音、音频路由（`Audio-03` + D14 插槽） | 双端明确区分总输出/D05/主机比例/输出音量/麦增益/只读电平；D14 延迟/蓝牙校准/Solo↔Sync 无数据隐藏 | 自动化通过（Mac + C++20）｜实机未执行 |
| `A10` | 麦克风选择与增益 | `AudioMixerDeckView` / `AudioMixerDeckControl` | 快音、输入与输出（`Audio-07`） | 双端严格区分已选与实际采集中（对齐真实有效消费端），标题展开与静音钮解耦 | 自动化通过（Mac + C++20）｜实机未执行 |
| `A11` | 分发麦克风 | `AudioMixerDeckView` / `AudioMixerDeckControl` | 快音、音频路由、输入与输出（`Audio-07`） | 双端按稳定 `hostId` 绑定（G03），离线停发并显「部分目标离线」，更换主机不继承授权 | 自动化通过（Mac + C++20）｜实机未执行 |
| `A12` | 自动回声消除 | `AudioSettingsPaneView` / `SettingsWindow` | 输入与输出、快音状态（`Audio-08`） | 双端区分「允许自动开启」偏好与「当前生效」状态 | 自动化通过（Mac + C++20）｜实机未执行 |
| `A13` | 虚拟麦克风 | `AudioSettingsPaneView` / `SettingsWindow` | 输入与输出（`Audio-08`） | 双端三态（`unchecked/missing/ready`），「获取驱动」不标就绪，须重检回读 | 自动化通过（Mac + C++20）｜实机未执行 |
| `A14` | 接管音量键 | `AudioSettingsPaneView` / `SettingsWindow` | 输入与输出 + 快捷键跳链（`Audio-08`） | Mac 保留 `Option` 调系统音量与权限跳链；Win 同步 `SetCapture` 失败回落真实态 | 自动化通过（Mac + C++20）｜实机未执行 |
| `A15` | 耳机断连保护 | `AudioMixerCoordinator` / `AudioMixerEngine` + `VolumeHUD` | 音频状态提示 + 只读 HUD（`Audio-09`/`Audio-01`） | 双端 HUD 只读不发解除静音，快音/`.audio`/`.io` 保留保护原因且切页/重绘不解除 | 自动化通过（Mac + C++20）｜实机未执行 |

### Group S — 通用、权限、快捷键与维护（`S01–S11`，11 项 · M7 / P4c）

| 编号 | 功能项 | 原有来源 | 新界面目标入口与组件 | 迁移实现与状态 | 测试状态 |
| --- | --- | --- | --- | --- | --- |
| `S01` | 系统权限引导 | `OnboardingView` / `PermissionManager` / `SettingsWindow` | 系统权限、独立引导（`System-01`） | Mac 保留 macOS 27+「设备控制和数据访问」且冷启不连弹、返回自动轮询、已探重检无弹窗；Win 直连防火墙+输入服务不仿 Mac 向导 | 自动化通过（Mac + C++20）｜实机未执行 |
| `S02` | 登录启动 | `LaunchAtLogin` / `Startup` | 启动与行为（`System-02`） | 双端写入后以系统真实回读为准，失败展示原因与重检；Win 含提升启动任务 | 自动化通过（Mac + C++20）｜实机未执行 |
| `S03` | Dock 可见性 | `SettingsView` (`showDockIcon`) | 启动与行为（`System-02`） | macOS 专属落地（说明隐藏后菜单栏仍可呼出），Windows 严格隐藏 | 自动化通过（Mac）｜Win 不适用（平台专属）｜实机未执行 |
| `S04` | 亮度键与目标 | `SettingsView` / `HotkeyConfig` | 快捷键（`System-03`） | Mac F1/F2 接管 + 固定屏离线返回 `nil` 绝不静默替换；Win 跟随鼠标/选中/全部同步 | 自动化通过（Mac + C++20）｜实机未执行 |
| `S05` | 亮度快捷键录制 | `SettingsWindow` / `HotkeyConfig` | 快捷键（`System-03`） | Windows 专属落地，`Base-08` 录制与 `K02` 冲突隔离、同步挂起平衡、不截断 3×Esc；Mac 隐藏 | 自动化通过（C++20）｜Mac 不适用（平台专属）｜实机未执行 |
| `S06` | 亮度键长按熄屏 | `BrightnessScreenOffStateMachine` / `BrightnessScreenOff.h` | 快捷键说明 + 亮度 HUD（`Audio-09`/`System-03`） | 双端状态机（停 1 → 松手长按 3s 进 0 → 唤醒 10）零退化且页面清晰说明 | 自动化通过（Mac + C++20）｜实机未执行 |
| `S07` | 媒体键反馈 | `VolumeHUD.swift` / `VolumeHud.cpp` | 系统反馈层（`Audio-09`） | 双端只读主题色板、非激活、逐屏定位、连按更新、自动消失 | 自动化通过（Mac + C++20）｜实机未执行 |
| `S08` | 版本与检查更新 | `UpdateChecker` / `Updater` | 关于 / 软件更新（`System-04`） | 双端展示当前版本、检查态/最新/可更新/更新日志、失败提供手动下载入口 | 自动化通过（Mac + C++20）｜实机未执行 |
| `S09` | 下载、校验及安装 | `AppUpdater` / `Updater` | 关于 / 软件更新（`System-04`） | 双端下载可取消 → 校验不可取消（100%!=通过）→ 安装不可取消（退出恢复软断开屏），失败保留恢复链接 | 自动化通过（Mac + C++20）｜实机未执行 |
| `S10` | 签名差异确认 | `AppUpdater.swift` (`SignatureTransitionAssessment`) | 系统原生确认框（`System-04`） | macOS 专属落地（稳定签名→`ad-hoc` 拦截，增 `.awaitingSignatureConfirm` 映射，取消回到可更新态）；Win 隐藏 | 自动化通过（Mac）｜Win 不适用（平台专属）｜实机未执行 |
| `S11` | 诊断日志 | `AppLogger` | 关于 / 诊断与日志（`System-05`） | 双端体积/详细开关/开目录/原生保存面板导出（区分取消/失败/成功）/二次确认清空（取消不清空），与 `D27` 严格分离 | 自动化通过（Mac + C++20）｜实机未执行 |

---

## 二、63/63 组件白名单收官核对

| 类别 | 组件范围 | 数量 | 落盘批次 | 核心承载文件（macOS / Windows） |
| --- | --- | --- | --- | --- |
| 基础组件 | `Base-01` – `Base-12` | 12 | P2 | `macos/Sources/App/UIBaseComponents.swift` / `windows/UIBaseComponents.h` |
| 窗口壳层 | `Shell-01` – `Shell-07` | 7 | P3 | `UIP3QuickPanelView.swift`, `UIP3ContextMenuView.swift`, `UIP3ControlCenterWindow.swift` / `UIP3QuickPanel.cpp`, `UIP3ContextMenu.cpp`, `UIP3ControlCenterWindow.cpp` |
| 显示器控制 | `Display-01` – `Display-11` | 11 | P4a | `UIP4DisplayComponents.swift`, `UIP4DisplayControlPage.swift` / `UIP4DisplayPage.cpp` |
| 排列与校准 | `Layout-01` – `Layout-05` | 5 | P4a | `UIP4LayoutComponents.swift`, `UIP4LayoutCalibrationPage.swift`, `DisplayIdentifierOverlay.swift`, `ScreenCalibrationOverlay.swift` / `UIP4LayoutPage.cpp`, `VolumeHud.cpp`, `ScreenCalibrationOverlay.cpp` |
| 协同与键鼠 | `Peer-01` – `Peer-07` | 7 | P4b | `UIP4LinkKvmTransferComponents.swift`, `UIP4LinkKvmTransferPages.swift`, `CursorPortalOverlay.swift` / `UIP4PeerPage.cpp`, `UIP4KvmPage.cpp`, `CursorPortalOverlay.cpp` |
| 剪贴板与传输 | `File-01` – `File-07` | 7 | P4b | `UIP4LinkKvmTransferComponents.swift`, `UIP4LinkKvmTransferPages.swift`, `TransferCapsuleView.swift` / `UIP4ClipFilesPage.cpp`, `TransferCapsuleHud.cpp` |
| 音频路由与 HUD | `Audio-01` – `Audio-09` | 9 | **P4c** | `UIP4AudioComponents.swift`, `UIP4AudioPages.swift`, `VolumeHUD.swift` / `UIP4AudioPage.cpp`, `VolumeHud.cpp` |
| 系统与维护 | `System-01` – `System-05` | 5 | **P4c** | `UIP4SystemSettingsPages.swift`, `OnboardingView.swift` / `UIP4SystemSettingsPages.cpp` |
| **合计** | **`Base` + `Shell` + `Display` + `Layout` + `Peer` + `File` + `Audio` + `System`** | **63 / 63** | **P2–P4c** | **全部组件均已接入 P2 双主题引擎、0 硬编码禁用蓝、0 Emoji、`Base-11` 纯平面** |
