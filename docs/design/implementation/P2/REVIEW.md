# P2 审查与验收记录

本表跟踪 P2 阶段（基线 `codex/ui-p1` = `8fcfe35`，最终被测代码 HEAD = `98e93ed`）的双端主题核心引擎、`Base-01`–`Base-12` 原生基础组件、共享主题包与测试夹具、集成对齐修正以及 L4 独立异构审校结论。`git diff --shortstat 8fcfe35..98e93ed`：54 files changed, 21462 insertions(+)，`git diff --check 8fcfe35..98e93ed` 零问题；`windows/TrayProtocol.h` 零改动，默认启动路径与既有主界面/托盘逻辑零改动。

## 集成对齐与审查发现处置表

| 编号 | 状态 | 发现位置与根因 | 修复提交 | 回归验证 | 结论与备注 |
| --- | --- | --- | --- | --- | --- |
| P2-R1 `toggle` 配方白名单越界 | **已关闭** | Wave 1 集成复测时，双端严格校验器一致拦截 `themes/hybrid-neumorphism/theme.json` 中 `recipes.toggle.states.selected` 对 `$color.selected` / `$color.onSelected` 的引用（违反 `THEME.md` §5.1：`track` 仅允许 `tile/hover/line`，`indicator` 仅允许 `ink/secondary`），且双端内置 `hybrid-neumorphism` 离线兜底与 JSON 存在局部色值/圆角偏差 | `e64f824` | `macos/Tests/UIThemeTests.swift`、`windows/tests/UIThemeTests.cpp`（磁盘主题包与内置定义 5 环境 × 23 色 × 21 公共变量 × 9 组件 0 差异） | `recipes.toggle` 修正为仅在 `hover` 修改 `track: "$color.hover"`，选中态反转由原生渲染器消费 `selected`/`onSelected` 语义令牌；同步放行 `Catalog.loadDirectory` 对随包 `themes/liquid-glass` 基准参考的校验且不覆写内置默认 |
| P2-R2 `Disabled` 状态文字默认色微差 | **已关闭** | Wave 2 双端共享夹具全量对齐测试捕获 `windows/UIThemeEngine.h:2641` 在 `ControlState::Disabled` 中施加内置 `Slot::Text = $color.secondary`，而 Swift `UIThemeResolver.swift` 与 `tests/ui-theme/valid/expected-snapshots.json` 保留 `$color.ink` | `59a0305` | `windows/tests/UIThemeTests.cpp` 移除漂移豁免分支后 3,382 条断言全绿；`./test.sh` 全绿 | 双端解析结果与 `expected-snapshots.json` 14 场景达成 0 漂移一致 |
| P2-R3 L4 非阻断观察项整改（4 项） | **已关闭** | L4 `claude-opus-5-5-medium` 审校给出 6 条 P2 非阻断建议，落地其中 4 项高价值改进：① `UIThemeGalleryWindow.swift` 示例设备名去除第三方商标改为中性名（`主控台 A`/`工作站 B`/`便携主机 C`）；② `UIThemeAdapter.swift` 限制 CWD `themes/` 回退仅限隔离预览模式；③ `build.sh` 复制 `themes/*/assets` 改用 `cp -RP` 并拦截符号链接或可执行位文件；④ `windows/UIBaseComponents.h` `Base-11` 移除无用 `ResolveHybridRelief` 死调用 | `98e93ed` | `./test.sh`、通用架构 `./build.sh`、`lipo`、`codesign --verify --deep --strict`、DR 无 `cdhash`、C++20 3,382 条断言全绿 | 其余 2 条留作后续阶段登记（见下节） |

## 独立异构审校记录（L4 `claude-opus-5-5-medium`）

- **审校目标**：detached HEAD 只读快照 `59a0305`（相对于基线 `8fcfe35`）
- **审校结论**：**`APPROVE`（0 项 P0/P1 阻断问题）**
- **逐项核验通过**：
  - `DESIGN.md` 红线：非负例正式主题包与全部新增 UI 代码中零 `#0071E3`/`#007AFF`、零 Emoji，翡翠绿 `#1A9E6F` 仅用于正面语义信号；
  - `THEME.md` v1 边界：两份主题包无未知字段、无数组/任意阴影数组、无脚本或 URL；`Base-11` 进度条双端在混合新拟态下均严格保持平面；状态优先级与 `disabled` 屏蔽 `hover/pressed/dragging` 双端一致；无障碍降级（减少动效、减少透明度、不支持玻璃、高对比度）双端数值完全一致；
  - 默认主窗口/托盘与 `windows/TrayProtocol.h` 零改动；macOS 预览入口严格由 `MIDISPLAY_PREVIEW_UI_P2=1` 隔离、不创建 `AppState`/`MenuBarController`、零 `UserDefaults` 写入、`Base-08` 局部键盘监听与滚轮监听销毁清理完备、`#available` 守卫覆盖 `macOS 15` 与 `macOS 26`；
  - `build.sh` 主题打包位于 `adb` 与主包分层签名之前，排除 `DESIGN.md`，未破坏稳定 DR；`MonitorSwitch.vcxproj` XML 合规且未见 `<wingdi.h>`/`min`/`max`/`GetObject`/`ERROR` 宏冲突。
- **L4 留存观察项（不阻塞 P2 收口）**：
  1. Windows WinUI 3 新增头文件（`UIThemeWinAdapter.h`、`UIBaseComponents.h`）当前仅登记为 `<ClInclude>` 且 Mac 侧无 MSVC/WinUI SDK，需在 Windows 实机或后续 P3 接入编译单元时经 MSVC `/std:c++20 /EHsc /permissive- /utf-8 /W4` 实编复核；
  2. `UIBaseShortcutMonitorController`（`@MainActor`）在 `deinit` 中访问 `keyMonitor`（Swift 5 模式下完全合法；若未来迁移 Swift 6 严格并发可改由 `nonisolated(unsafe)` 或仅在 `onDisappear` 清理）。

## 复核清单与当前结论

- [x] `git diff --check 8fcfe35..98e93ed` 零问题；`windows/TrayProtocol.h` 及既有默认主界面/托盘代码零改动。
- [x] 63 组件 × 13 样式组 × 15 部位白名单真源（`tests/ui-theme/components-registry.tsv`）、`expected-snapshots.json` 14 场景与 `invalid/manifest.tsv` 27 个负例经 Swift 与 C++20 双端全量校验 0 漂移。
- [x] L4 独立异构审校（`claude-opus-5-5-medium`）结论为 **`APPROVE`（0 项 P0/P1）**，4 项 P2 优化已落地于 `98e93ed` 并完成完整复测。
- [x] macOS 通用架构构建（`x86_64 arm64`）、分层稳定签名（无 `cdhash`）、`Resources/themes/` 打包、`./test.sh` 与 3 轮进程级 `MIDISPLAY_PREVIEW_UI_P2` 冒烟全部通过。
- [ ] Windows 实机 MSVC/WinUI 3 编译运行（`UIThemeTests.cpp`、`UIThemeWinAdapter.h`、`UIBaseComponents.h`、`MonitorSwitch.vcxproj`）与 macOS 交互式 GUI 视觉手测，诚实标注为未运行/待实机验收。
