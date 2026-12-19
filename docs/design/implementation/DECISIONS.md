# 决策记录

沿用 [G01–G12](../P0_REVIEW.md) 的修订结论和 [迁移表](../UI_MIGRATION.md)。P0 的历史观察不随实施结果改写。

| 编号 | 本轮采用的决定 | 依据与复核点 |
| --- | --- | --- |
| D01 | 默认旧路径，P1 只显式启用 | 尚未完成双端冷启动取证。缺少能力时保持旧窗口可用 |
| D02 | 双端共享行为与样例，分别使用 Swift 与 C++ | 保持 swiftc、macOS 13 和原 WinUI 工程。禁止增加浏览器运行时 |
| D03 | 设备靠稳定身份定位，名称仅用于显示 | 同名替换、空身份和重复身份必须拒绝定向动作 |
| D04 | 只在调用处理器前回退 | 失败后无法确认另一端是否已接收，重试可能重复执行 |
| D05 | 不扩展高频快照或现有命令号 | Ready 可选协商只决定入口能力。旧端必须仍可用 |
| D06 | 独立记录只读启动，保护旧配置 | 损坏和未来版本留存原值。P1 不提交候选主题 |
| D07 | P1 先交接已有试点 | 刷新和明确设置目标可复用原方法。普通设置仍保留上次分区。亮度只用假接收器 |
| D08 | 保留两套主题的设计资料 | Liquid Glass 与 Hybrid Neumorphism 共用行为。视觉约束仍遵循根 DESIGN.md 和实施计划第 1 节 |
| D09 | 导航历史退化跳重与原子提交（Q1 / N4） | `Router.step` / `Store::Dispatch` 在副本上循环 pop 跳过退化重合项，全部重合时返回 `unavailable` 且保留原历史；仅在 `sink` 成功后原子提交，并双端统一 `maxHistory = 64`。提交 `ba5640d`、`c32db9b`，L4 审校通过，Mac 单测与 C++20 辅助复核通过 |
| D10 | 观察者回调替换采用单调递增 `token` 快照（Q2） | 双端维护单调递增 `nextToken` / `nextToken_`；派发前按 `token` 升序快照 `(key, token)`，执行前校验 `revision == version` 与 live `entry.token == item.token`，确保同轮被替换的旧闭包绝不执行，新闭包于下一轮生效。提交 `ba5640d`、`c32db9b`，L4 审校通过 |
| D11 | 控制器身份键弱引用与窗口销毁显式清理（Q4） | macOS 适配器改用 `ControllerKey`（`.smart(UUID)` / `.external(UUID)`）配合 `weak var controller: AnyObject?` 与 `===` 校验，消除指针 ABA 与同 UUID 重建丢订阅；Windows 于 `App::MessageProc` 的 `WM_NCDESTROY` 分支重置 `m_transition`、清空 `m_policy`、置空匹配 `m_endpoint` 并清零 `GWLP_USERDATA`。提交 `ba5640d`、`c32db9b`；实机热插拔与跨进程重连仍待实机补测 |
| D12 | `"previous": null` 解码与跨端记录长度边界（Q5） | Windows `UIThemeRecord.h` 先经 `GetNamedValue(L"previous")` 校验 `JsonValueType::Null` 与 `Object`，再调 `GetNamedObject`（规避 `<windows.h>` `GetObject` 宏冲突）。记录跨端单位现状：macOS 按 UTF-8 `4096` 字节、Windows 按 UTF-16 `4096` 码元上限校验；双端单测均覆盖 4096 通过 / 4097 拒绝且不覆写原值/旧键。提交 `ba5640d`、`c32db9b` |
| D13 | P1 协议冻结红线与 N1 / N3 / N5 分期排期 | 本阶段严禁改动 `windows/TrayProtocol.h` 与旧业务默认值。**N1**（`SystemDisplay.cpp:1381` 写入 82–105+ UTF-16 字符路径被 `stableKey[96]` 截断后在 `UITransition.h:146,166` 退化为空身份）与 **N3**（`MonitorController.swift:48` 与 `TrayProtocol.h:454` 默认 `backlight = 0` 与非内置写入下限 `1` 的契约差异）登记排入 **P3**；**N5**（`TrayHost.cpp:841-848` 启用 `MIDISPLAY_UI_P1=1` 时托盘侧调用 `RoInitialize` + `JsonObject::Parse`）列入 Windows 实机 `TrayMemory.ps1`（`< 15 MiB` 私有工作集）必测回归项 |
| D14 | 前瞻对齐未来 Rust 共享内核 `core-rs` 的 P2/P4 UI 状态插槽（N6） | 当前 P1 `Summary` 冻结单对端 `connected: Bool` 与 `outputs: Int` 以保持最小改动面。明确登记在 **P2/P4** 随 `core-rs` 演进预留扩展插槽：① 多节点 `peers: [PeerSummary]`（$N \ge 2$）；② M7 零回声同步音频每输出延迟微调（ms）、蓝牙校准与 Solo↔Sync 状态徽章；③ 远期 Phase 5 `active_agent_session` 状态插槽。注：仓库当前尚未合入 `docs/RUST_CORE_SPEC.md`，待对应规范落地后同步引用 |
| D15 | P2 双端自研严格 RFC-8259 JSON 解析器与 `toggle` 配方白名单边界 | `Foundation.JSONSerialization` 会静默覆盖重复键，不满足 `THEME.md` §4.1 契约；双端（Swift `UIThemeValidator.swift` + C++20 `UIThemeEngine.h`）统一实现 256 KiB / 12 层深度限制、拒绝重复键与非法字面量的严格解析器。依据 `THEME.md` §5.1，`toggle` 组的 `track` 仅允许 `tile/hover/line`、`indicator` 仅允许 `ink/secondary`，因此 `hybrid-neumorphism` 不在 `recipes.toggle.states.selected` 中引用 `$color.selected`/`$color.onSelected`，由原生开关渲染器结合位置与反相令牌表达选中态（提交 `e64f824`，双端 0 漂移） |
| D16 | P2 `Disabled` 状态基色对齐与混合新拟态 `Base-11` 强制平面 | 双端解析器统一在 `ControlState.disabled` 激活时屏蔽 `hover`/`pressed`/`dragging` 并保留基础静态文字色（除非主题显式声明 `disabled` 覆盖），消除 C++ 引擎 `2641` 行原有文字降暗漂移（提交 `59a0305`）。混合新拟态仅对按钮、开关、滑杆与悬浮控件提供克制的 `color.rim`/`color.shadow` 触感反馈，关闭阴影或高对比度时退化为清晰 `color.line` 轮廓；`Base-11` 进度指示器双端强制保持平面清晰，严禁施加凹凸阴影（提交 `98e93ed`，L4 `APPROVE`） |
| D17 | `MIDISPLAY_PREVIEW_UI_P2=1` 零副作用隔离预览入口与主题资产封口校验 | macOS 仅当环境变量 `MIDISPLAY_PREVIEW_UI_P2` 精确等于 `"1"` 时直接启动独立 `UIThemeGalleryWindowController` 并提前返回，跳过 `AppState`、`MenuBarController`、设备/音频/网络服务与 `UserDefaults` 持久化（退出亦不触发 `restoreSystemDisplaysBeforeExit`），可安全与生产实例区分且默认零改动。`build.sh` 仅复制 `themes/*/theme.json` 与经无符号链接/无执行位校验的 `assets/`（排除 `DESIGN.md`）至 `Contents/Resources/themes/`，且位于 `adb` 与主包分层签名之前（提交 `98e93ed`，`codesign` 与 DR 无 `cdhash` 全绿） |

新增决策需记录任务号、问题、可复现实例、兼容性影响、采用方案、确认人及验证结果。遇到业务语义、协议布局或 UI 范围变化时先登记并交回当前主责团队评审与用户确认，继续其余独立任务。
