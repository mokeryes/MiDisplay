# P3 审查与验收记录

本表跟踪 P3 阶段（基线 `feat/ui-refactor` = `002a69d`，最终被测代码 HEAD = `1f1ba3a`）的双端原生窗口壳（`Shell-01`–`Shell-07`）、首条真实亮度操作闭环（`Display-01` / `Display-02` / `Base-06` 与 `COMPONENTS.md` §4.2 热插拔身份锁定）、P1 遗留项 N1 / N3 根修以及 L4 独立只读审校结论。`git diff --shortstat 002a69d..1f1ba3a`：35 files changed, 12705 insertions(+), 115 deletions(-)，`git diff --check 002a69d..1f1ba3a` 零问题；`core-rs/`、`docs/RUST_CORE_SPEC.md` 与音频同步底层零改动；默认启动路径（未设开关）与 `MIDISPLAY_LEGACY_UI=1` 救援开关均严格保持旧界面零改动。

## L4 独立审校发现与清零处置表

- **审校执行者**：L4 只读审校（`gemini-4-neon-high`，`--mode plan`，detached HEAD 只读快照 `fb057a1`；因本轮 `3p` 配额处于红区，按任务简报与配额门控自动切换至 `gemini-4-neon-high`）
- **初审检出**：2 项 P0、8 项 P1、7 项 P2（合计 17 项）
- **终审状态**：**全部 2/2 P0、8/8 P1、7/7 P2 已在 Wave 4 修复合入（`a6ffb27`、`bfff981`，集成于 `1f1ba3a`）并经回归验证清零**

| 编号 | 级别 | 状态 | 发现位置与根因 | 修复提交 | 回归验证与结果 |
| --- | --- | --- | --- | --- | --- |
| P3-L4-P0-1 | **P0** | **已关闭** | Windows `Command::SetBacklight` 仅带亮度数值不带目标身份，UI 缓存快照落后于托盘状态时，拔屏同名替换会误写新占位的 `m_selectedIndex` 屏幕（违反 `COMPONENTS.md` §4.2 与 D03） | `bfff981` | `TrayProtocol.h` 新增 `SetBrightnessByTargetId = 5` 与 POD `SetBrightnessByTargetPayload`（不改动既有命令号与 `Snapshot` 布局）；`AppState::SetBrightnessByTargetId` 在托盘权威线程按 `smart:` / `external:` / `builtin:` 唯一匹配写入并在缺失/重复/离线/休眠/越界时直接丢弃；`UIP3ShellTests.cpp` 404 项检查通过 |
| P3-L4-P0-2 | **P0** | **已关闭** | Windows `UIP3QuickPanel` / `UIP3ContextMenu` / `UIP3ControlCenterWindow` 的 WinRT 与 `UIBase` 回调仅捕获裸 `[this]` 且析构未撤销 `event_token`，`WM_NCDESTROY` 释放后可能触发 UAF | `bfff981` | 三类均保存并析构撤销全部 `winrt::event_token`（`Closing`/`Activated`/`ActualThemeChanged`/`Loaded`/`PreviewKeyDown`）并关闭窗口；全部 lambda 改为 `[this, alive = m_alive]` 且首行守卫 `if (!alive || !*alive) return;`；静态扫描确认 0 处裸 `[this]` |
| P3-L4-P1-1 | **P1** | **已关闭** | macOS `Store.dispatch(.open)` 在调用 presenter 前已剥离缺失的 `route.object`，导致缺失目标降级提示不可达，且运行中热拔除未更新 `currentRoute` 与提示 | `a6ffb27` | `UITransitionAdapter` 在 `dispatch` 前校验原始路由并记录降级原因；`synchronize()` 检测到在看目标消失时立即降级 `currentRoute` 并显示 `missingTargetNotice` |
| P3-L4-P1-2 | **P1** | **已关闭** | Windows 概览卡与后退/前进未在 `Normalize` 前记录缺失目标提示，且目标拔出后详情亮度滑块立即自动绑定至替换屏 | `bfff981` | `App::DispatchUI` 在 `Store::Dispatch` 前预检原始路由与 `PeekBackRaw`/`PeekForwardRaw`；`SyncDisplayBrightnessSlider()` 在 `MissingTargetNotice` 非空时强制 `SyncUnsupported()` 挂起写入直至用户显式选屏或关闭横幅 |
| P3-L4-P1-3 | **P1** | **已关闭** | Windows 控制中心侧边栏点击与后退/前进污染 `returnSource_`，且未更新后退/前进按钮启用态 | `bfff981` | `UITransition::Store` 暴露 `CanGoBack()` / `CanGoForward()`；侧边栏点击先调 `SelectSidebarPage`，历史步进加 `m_isHistoryStep` 守卫不覆写来源；`UpdateToolbarAndNotices()` 实时同步按钮可用态 |
| P3-L4-P1-4 | **P1** | **已关闭** | macOS `UITransitionAdapter` 维护的影子历史数组在 D09 退化跳重时会与 `Store.router` 失步 | `a6ffb27` | `UITransition.Router` 暴露 `canStep(forward:resolve:)` / `canGoBack(in:)` / `canGoForward(in:)`，删除适配器影子历史数组；`UITransitionTests.swift` 补 D09 跳重回归用例 |
| P3-L4-P1-5 | **P1** | **已关闭** | Windows 快捷面板「恢复软断开屏幕」发送 `-1`（当前活跃槽位），在非首屏软断开时可能误切其他屏幕 | `bfff981` | 改为扫描 `monitors[]`（`isManualSoftDisconnected \|\| isAutoSoftDisconnected`）与 `physicalDisplays[]`（`isSoftDisconnected`，传 `100 + i`），找不到时回退 `Command::Refresh` |
| P3-L4-P1-6 | **P1** | **已关闭** | macOS 快捷面板将顶栏、三页导航与底部退出栏一并包进 `ScrollView`，小屏溢出时违背 E09 导航与退出可达性 | `a6ffb27` | 重构 `MenuBarController` 与 `UIP3QuickPanelView`，固定顶栏+三页导航于顶部、底部校准+退出栏于底部，仅中间活跃页内容区滚动 |
| P3-L4-P1-7 | **P1** | **已关闭** | macOS 控制中心按单次 Esc 关闭窗口，违背 `INTERACTION.md` §3.2 优先级 6（Mac 保留原生 `Cmd+W`） | `a6ffb27` | `UIP3Shell.EscPriorityResolver` 引入 `EscPlatform`（`.macOS` / `.windows`）与 Windows 对齐；Mac 控制中心单次 Esc 仅取消拖拽/瞬态操作，不关闭窗口；补回归单测 |
| P3-L4-P1-8 | **P1** | **已关闭** | Windows `BaseRangeState::SyncUnknown(false)` 未清除 `dragging_`/`draftValue_`，且 `Base06RangeSliderControl` 未在失效时释放指针捕获 | `bfff981` | `SyncUnknown(false)` 清空 `dragging_`/`draftValue_`；`Base06RangeSliderControl` 在禁用/不支持时调用 `trackHost.ReleasePointerCaptures()`；`UIThemeTests.cpp` 补回归断言（3,391 assertions 全绿） |
| P3-L4-P2-1～P2-7 | **P2** | **已关闭** | 7 项非阻断打磨：双端 `endInteraction` 平衡、Windows 侧边栏按 `m_policy.Permits` 动态标注经典页、`MIDISPLAY_UI_THEME=1` 双端预览覆盖口径统一、Windows `onBegin` 补发 `BeginBacklightDrag`、Home 改由 `m_summary` 投影、macOS 侧边栏实色降级、Windows 右键菜单开关传播 `enabled` | `a6ffb27`、`bfff981` | 全部 7 项落地并通过 `./test.sh`、通用 `./build.sh` 与 C++20 测试回归 |

## 红线与合规复核清单

- [x] `git diff --check 002a69d..1f1ba3a` 零问题；`core-rs/`、`docs/RUST_CORE_SPEC.md` 与音频同步底层零改动。
- [x] `DESIGN.md` 硬禁项扫描通过：全部新增 P3 壳与组件零 `#0071E3` / `#007AFF` 蓝、零 Emoji、零 Apple 商标、零写死主题色/圆角/字体（全部消费 P2 主题引擎快照与 `Base-01`–`Base-12`）。
- [x] Windows 安全与内存红线：`TrayHost.cpp` 零 WinUI/XAML/d3d11 头文件，零 `cmd.exe`/`netsh.exe`/`schtasks.exe`，`MonitorSwitch.vcxproj` XML 合规且全部 8 个新增 `.h`/`.cpp` 文件已登记。
- [x] N1（`StableKeyCapacity = 160` + `FormatStableKey`）与 N3（`BacklightAvailability` + `MonitorController.hasKnownBacklight` + `normalizeScreenBrightness` 非内置写入下限 `1`）双端代码与纯逻辑单测全部落地通过。
- [x] 默认入口（零环境变量）与 `MIDISPLAY_LEGACY_UI=1` 救援开关均严格保持旧界面路径；新壳由 `MIDISPLAY_UI_NEW=1`（或 `MIDISPLAY_UI_P1=1` + `MIDISPLAY_UI_BATCHES`）显式启用，未迁移批次自动回退旧界面且遵循 D04 不二次调用。
- [x] macOS 全量 `./test.sh`、通用架构 `./build.sh`（`x86_64 arm64`）、分层稳定签名（`codesign --verify --deep --strict`、DR 锚定 `subject.OU = R743M6RVJ8` 且不含 `cdhash`）全部通过。
- [ ] Windows 实机 MSVC / WinUI 3 全量编译、托盘私有工作集 `< 15 MiB`（`TrayMemory.ps1`）实测，以及双端真实显示器热插拔与 GUI 交互手测（`T01`/`T02`/`T03`/`T13`/`T15`），受当前无 Windows 实机与保护本机在线生产实例约束，**诚实标注为 `未执行（需实机）`**。
