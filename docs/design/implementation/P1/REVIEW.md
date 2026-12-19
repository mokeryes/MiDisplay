# P1 审查与验收记录

本表跟踪 P1 阶段（基线 `START` = `3450108`，当前代码 HEAD = `a9d56e3`）的全部静态审查线索（Q1–Q5）、独立审计增补项（N1–N6）及 L4 独立异构审校结论。`git diff --stat 3450108..a9d56e3`：7 files changed, 1159 insertions(+), 136 deletions(-)，`git diff --check` 零问题；`windows/TrayProtocol.h` 零改动，默认关闭路径零改动。

## 既有审查项（Q1–Q5）处置结果

| 编号 | 状态 | 修复位置（文件与行号） | 修复提交 | 回归用例位置 | 结论与备注 |
| --- | --- | --- | --- | --- | --- |
| Q1 历史重合 | **已关闭** | Swift：`macos/Sources/Core/UITransition.swift` L56–61（`Route.resolving(in:)`）、L77–98（`Router.step(forward:resolve:)` 循环 pop 退化并跳过重合项）、L200–221（`Store.dispatch` 副本演进、仅 `sink` 成功后原子提交）；Windows：`windows/UITransition.h` L241–247（`Store::Normalize`）、L290–379（`Store::Dispatch` 副本循环退化跳过重合项、全重合返回 `Result::Unavailable` 且零变更、仅 `sink` 成功后提交） | `ba5640d` / `c32db9b` | `macos/Tests/UITransitionTests.swift` L234+（`C05 / C06 / Q1 / N4`）；`windows/tests/UITransitionTests.cpp` L332+（`CheckNavigation()` Q1 Scenario 1–5） | 双端一致消除失效项死锁与半提交；Mac 单测与 C++20 辅助复核通过 |
| Q2 监听替换 | **已关闭** | Swift：`macos/Sources/Core/UITransition.swift` L160–173（单调递增 `nextToken: UInt64`）、L183–190（按 `token` 升序快照 `(key, token)`，派发前校验 `revision == version` 与 live `entry.token == item.token`）；Windows：`windows/UITransition.h` L229–239（`ObserverEntry{token, callback}` 与 `nextToken_`）、L253–284（按 `token` 升序快照 `snapshotKeys`，拷贝 `cb` 前校验 `revision_ == version` 与 `it->second.token == token`） | `ba5640d` / `c32db9b` | `macos/Tests/UITransitionTests.swift` L181+（`C03 / Q2`）；`windows/tests/UITransitionTests.cpp` L270+（`CheckObservers()`） | 统一约定：同轮替换后旧闭包绝不执行，新闭包下一轮生效；双端单测已对齐 |
| Q3 身份与选中 | **已关闭** | 双端 `Summary.target` / `Summary::Target` 拒绝空 key 与重复 key；投影层（`UITransitionAdapter.swift`、`UITransition.h` `Project`）均清除无效 `selected`，定向 `brightness` 全部返回 `unavailable` | `ba5640d` / `c32db9b` | `macos/Tests/UITransitionTests.swift` L116+（`C01 / Q3`）；`windows/tests/UITransitionTests.cpp` L97+（`CheckProjectionAndBrightness()`） | 有效防止空身份/重复身份误定向 |
| Q4 生命周期 | **代码已修复（实机待补测）** | Swift：`macos/Sources/App/UITransitionAdapter.swift` L13–21, L39–50, L64（`[ControllerKey: DisplaySubscription]`，以 `.smart(UUID)` / `.external(UUID)` 键配合 `weak var controller: AnyObject?` 与 `===` 校验）；Windows：`windows/App.cpp` L269–275（`App::MessageProc` 新增 `WM_NCDESTROY` 分支，复位 `m_transition`、清空 `m_policy`、置空匹配 `m_endpoint` 并清零 `GWLP_USERDATA`） | `ba5640d` / `c32db9b` | 静态审查与构建通过（见 L4 审校） | 消除指针 ABA、同 UUID 重建丢订阅与销毁残留；Mac 第二台外接屏热插拔与 Windows 跨进程重连仍需实机补测 |
| Q5 配置保护 | **已关闭** | Windows：`windows/UIThemeRecord.h` L56–66（先经 `GetNamedValue(L"previous")` 校验 `JsonValueType::Null` 与 `Object`，再经 `GetNamedObject` 解码，同时规避 `<windows.h>` `GetObject` 宏冲突） | `ba5640d` / `c32db9b` | `macos/Tests/UITransitionTests.swift` L401+（`C08 / Q5`）；`windows/tests/UITransitionTests.cpp` L529+（`CheckPreferences()`，含 4096/4097 UTF-16 码元与 `REG_DWORD` 原值零变动） | 覆盖 `"previous": null`、省略 `previous`、非法字段类型、非法 `appearance`、4096/4097 边界、非 `Data`/`REG_SZ` 值与损坏/未来版本零覆写。Windows 注册表与 WinRT JSON 运行仍待实机 MSVC 执行 |

## 独立审计增补项（N1–N6）处置表

| 编号 | 问题描述 | 处置状态 | 落点与后续安排 |
| --- | --- | --- | --- |
| N1 | Windows `SystemDisplay.cpp:1381` 将 82–105+ UTF-16 字符的 CCD `monitorDevicePath` 写入 `TrayProtocol.h:406, 414` 的 `wchar_t stableKey[96]`（95 字符截断）；`UITransition.h:146, 166` 将 `size >= 95` 判为截断并退化为空身份 `L""` | **登记排入 P3** | 本阶段严禁改动 `TrayProtocol.h`；排入 P3 协议/身份哈希升级处理 |
| N2 | macOS 外接屏在线判定原使用 `monitor.display.isActive && monitor.display.isOnline`，与真源（`ExternalDisplayController.swift:82`、`AppState.swift:555` 的 `\|\|` 语义）不一致 | **已修复** | `ba5640d`：`macos/Sources/App/UITransitionAdapter.swift` L67 修正为 `monitor.online` |
| N3 | `MonitorController.swift:48` 与 `TrayProtocol.h:454` 默认 `backlight = 0`，当前投影允许 `0` 但非内置屏写入下限为 `1` | **登记排入 P3 / 上游契约** | 记录为上游既有默认值契约，本阶段不破坏旧业务默认行为 |
| N4 | Swift `Router.step(forward: true)` 推入 `past` 时缺失 `maxHistory = 64` 上限裁剪，且双端单测对 CWD 存在隐式夹具路径依赖 | **已修复** | `ba5640d` / `c32db9b`：`UITransition.swift` L82 补齐 `maxHistory = 64` 裁剪（对齐 C++ `UITransition.h:374`）；补齐 `fixtureURL`（`UITransitionTests.swift:3`）与 `ResolveFixture`（`UITransitionTests.cpp:32`）夹具路径回退解析 |
| N5 | `windows/TrayHost.cpp:841-848` 开启 `MIDISPLAY_UI_P1=1` 时在托盘侧调用 `RoInitialize` + `JsonObject::Parse` | **待 Windows 实机必测** | 列入 Windows 实机 `TrayMemory.ps1`（`< 15 MiB` 私有工作集）必测回归项 |
| N6 | 当前 P1 `Summary` 冻结单对端 `connected: Bool` 与 `outputs: Int`，需前瞻对齐未来 Rust 共享内核演进 | **已登记架构决策** | 已写入 [DECISIONS.md](../DECISIONS.md)（`D14`）：P2/P4 预留多节点 `peers: [PeerSummary]`（$N \ge 2$）、M7 零回声同步音频每输出延迟微调（ms）/蓝牙校准/Solo↔Sync 状态徽章及 Phase 5 `active_agent_session` 插槽（注：仓库当前尚未合入 `docs/RUST_CORE_SPEC.md`） |

## 独立异构审校记录（L4 `claude-opus-5-5-medium`）

- **审校目标**：detached HEAD `a9d56e3`（相对于基线 `3450108`）
- **审校结论**：**`APPROVE`（0 项 P0/P1 阻断问题）**
- **核验要点**：Q1–Q5、N2、N4、MSVC `/std:c++20 /EHsc /permissive- /utf-8 /W4` 与 C++/WinRT 静态兼容性及默认关闭路径零回归均通过。
- **精简 P2 观察项（共 7 条，不阻塞本轮收口，留供后续阶段参考）**：
  - 跨端记录上限单位差异说明（macOS UTF-8 4096 字节 vs Windows UTF-16 4096 码元，已同步登记 `D12`）；
  - P2 接入真实定向写入前需再次确认 macOS 软断开语义；
  - `Router.clearMissingTarget()` 未使用方法清理；
  - `Decode(std::wstring_view)` 的 NUL 结尾约束；
  - Windows 回调路径禁止销毁 `m_endpoint` 的调用约束；
  - 其余不阻塞的局部可维护性建议留待 P2/P3 按需清理。

## 复核清单与当前结论

- [x] `git diff --name-status origin/codex/ui-foundation..a9d56e3` 仅含已说明的源文件、样例、测试（14 文件，无 `TrayProtocol.h` 改动）。
- [x] 针对 `3450108..a9d56e3` 执行 `git diff --check` 零问题，审读接线点确认无业务方法、协议布局、UI 布局和构建发布策略变更。
- [x] 逐项更新 [验收清单](TESTS.md) 与 [进度](../PROGRESS.md)，诚实标出未测平台、硬件限制与未运行项。
- [x] 完成 L4 独立异构审校（`APPROVE`，0 项 P0/P1 阻断问题）。
- [ ] Windows 实机 MSVC 编译/`TrayMemory.ps1`、`W02` 跨进程握手、Win `N01–N04` 与 Mac 交互式 GUI `N01–N04`（含外接屏热插拔）实机补测，待用户验收流程安排。

| 批次 | 发现与影响 | 复现/验证命令 | 修改提交 | 复测与证据 | 审查人及结论 |
| --- | --- | --- | --- | --- | --- |
| macOS 修复 | Q1–Q5、N2、N4 与夹具解析 | `./test.sh`、`./build.sh`、`lipo`、`codesign` | `ba5640d`（合入 `d5065e4`） | macOS 27.2.1 `arm64` 全绿；通用架构 `x86_64 arm64`；稳定签名无 `cdhash` | L4 `claude-opus-5-5-medium`：`APPROVE` |
| Windows 修复 | Q1–Q5 与 C++ 契约测试硬化（含 N4 夹具解析） | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows`（纯头文件辅助） | `c32db9b`（合入 `a9d56e3`） | 纯头文件核心逻辑零警告通过；**MSVC `B01` 与 Win 实机仍未运行** | L4 `claude-opus-5-5-medium`：静态兼容 `APPROVE` |

**当前结论**：**代码修复、L4 独立异构审校与 macOS 自动化/构建签名门禁已通过；Windows MSVC/实机项与 Mac 交互式 GUI/热插拔项诚实保留未运行/待实机验收状态。** 分支推送至 `origin/codex/ui-p1` 后等待用户验收与实机补测决定是否合入 `dev` 及启动 P2。
