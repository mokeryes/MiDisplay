# 工程进度

当前状态：**P2 双主题引擎底座 + `Base-01`–`Base-12` 基础组件 + Mac 隔离双主题样件窗口代码（`98e93ed`）、L4 独立异构审校（`APPROVE`，0 项 P0/P1）与 macOS 全量测试/通用构建/稳定签名已达标**，准备落盘集成分支 `feat/ui-refactor` 自动串联 P3（严禁触碰 `dev`/`main`）；Windows 实机 MSVC/WinUI 3 编译运行与人工 GUI 手测诚实保持未运行状态，待后续实机补测。

| 阶段 | 现状 | 下一项证据 |
| --- | --- | --- |
| P0 | G01–G12 已整理，R01–R05 未在 P1 内替代 | [实机基线](../P0_BASELINE.md) 分平台保留结果 |
| P1-01～03 | 已修复 Q3/N2 并经 Mac 单测与 C++20 辅助复核通过 | Windows 实机 `UITransitionTests.cpp` 复跑 |
| P1-04～06 | 已修复 Q1/Q2/N4（`maxHistory = 64`、单调 `token`、历史退化跳重原子提交） | Windows 实机 `CheckObservers()` / `CheckNavigation()` 复跑 |
| P1-07～08 | 已修复 Q4/Q5（`ControllerKey + weak`、`WM_NCDESTROY`、`"previous": null`、4096/4097 边界）与夹具解析；Mac 隔离 `UserDefaults` 验证通过 | Windows 实机 `CheckPreferences()`（WinRT JSON + 注册表）、`W01–W02` 跨进程握手与重连 |
| P1-09 | Mac 3 轮进程级环境变量子进程实测通过；默认关闭路径与 `TrayProtocol.h` 零改动 | 双端完整应用冷启 GUI `N01–N04` 与 Mac 第二台外接屏热插拔实测 |
| P1-10 | **macOS `B02` 通过**（版本 `2.8.0`、`x86_64 arm64`、稳定签名无 `cdhash`）；L4 `claude-opus-5-5-medium` 审校 **`APPROVE`** | Windows 实机 `B01`（MSVC `/std:c++20 /W4` + `msbuild Release x64` + `TrayMemory.ps1` 含 N5 `< 15 MiB`） |
| P2 | **代码与 Mac 门禁已通过（`98e93ed`）**；L4 `claude-opus-5-5-medium` 审校 **`APPROVE`**（0 P0/P1）；双端引擎与共享夹具 0 漂移 | 落盘 `feat/ui-refactor` 自动串联 P3；待 Windows 实机 MSVC/WinUI 3 编译运行及用户 Mac 样件窗实机手测（见 `P2/TESTS.md`） |
| P3–P7 | 排队串联中（P3 挂载于 `--after m-fe99-ui-p2-theme-base`） | P2 落盘 `feat/ui-refactor` 后自动拉起 P3 |

## 编码 Agent 追加记录

每个提交或验收批次追加一行。结果使用通过、失败、阻塞、未运行、不适用。不适用需给出平台依据。验收报告引用被测代码 SHA，随后另存文档提交。

| 任务及用例 | 平台与环境 | 被测提交 | 结果 | 脱敏证据或阻塞原因 | 后续负责人 |
| --- | --- | --- | --- | --- | --- |
| P1-01～10 代码修复（Q1–Q5、N2、N4） | macOS / Windows 源码 | `ba5640d`、`c32db9b`（合入 `a9d56e3`） | 通过 | `git diff --stat 3450108..a9d56e3`：7 files, +1159/-136；`git diff --check` 零问题；`TrayProtocol.h` 零改动 | 主责团队 |
| P1-10 L4 独立异构审校 | detached HEAD（静态/兼容性审校） | `a9d56e3` | 通过 | `claude-opus-5-5-medium`：`APPROVE`（0 项 P0/P1 阻断问题；7 条不阻塞 P2 观察项已记入 `P1/REVIEW.md`） | 主责团队 |
| B02 + Mac 侧 C01–C08 | macOS 27.2.1（26B131）`arm64` | `a9d56e3` | 通过 | `./test.sh` 全绿（含 `UITransition Swift tests passed`、`LocalSeamWarpAndDiagTests: 84 passed` 等）；`./build.sh` 2.8.0 成功；`lipo`: `x86_64 arm64`；`codesign --verify --deep --strict` 退出码 0；DR 含 `subject.OU = R743M6RVJ8` 且不含 `cdhash` | 主责团队 |
| Mac 进程级 env / 隔离 `UserDefaults`（N01/N04 局部） | macOS 27.2.1（26B131）`arm64` | `a9d56e3` | 通过 | 3 轮 Swift 子进程验证默认/启用/救援优先；隔离域零写入且损坏值原样保留；本机 `com.midisplay.app` 未产生 `MiDisplay.UI.ThemeRecord` | 主责团队 |
| Windows 纯头文件核心逻辑辅助复核 | macOS `clang++ -std=c++20 -Wall -Wextra -Werror -I windows` | `a9d56e3` | 通过 | 仅 `windows/UITransition.h` 零警告通过及独立逻辑自检（不替代 `B01` MSVC 全量编译与 WinRT/注册表运行） | 主责团队 |
| B01 + Win C01–C08 + W01/W02 + Win N01–N04（含 N5） | Windows VS 2022 x64 实机 | `a9d56e3` | 未运行 | 当前无 Windows 实机/SDK；须补跑 MSVC `/std:c++20 /EHsc /permissive- /utf-8 /W4`、`msbuild Release x64`、`TrayMemory.ps1`（N5 `< 15 MiB`）与 4 组合跨进程握手 | Windows 实机验收 |
| Mac 完整应用冷启 GUI（N01–N04）与外接屏热插拔 | macOS 27.2.1 桌面现场 | `a9d56e3` | 未运行 | 本机生产实例 `/Applications/MiDisplay.app`（PID 67952）运行中且无单实例互斥，为保护现场未双开实机 App；当前仅单台 `Mi Monitor` 在线，无第二台外接屏可热插拔 | 用户 / 实机验收 |
| P0 基线 R01–R05 | 双端实机 | 基线 `48eb52a` | 未运行 | P1/P2 不替代 P0 独立基线，继续在 `docs/design/P0_BASELINE.md` 跟踪 | 用户 / 实机验收 |
| P2 主题引擎、共享夹具、`Base-01–12` 与 Mac 样件窗 | macOS / Windows 源码 | `98e93ed`（基线 `8fcfe35`） | 通过 | `git diff --shortstat 8fcfe35..98e93ed`：54 files, +21462 行；`git diff --check` 零问题；`TrayProtocol.h` 与默认启动路径零改动 | 主责团队 |
| P2 L4 独立异构审校 | detached HEAD（静态/兼容性审校） | `59a0305`（4 项 P2 优化落地 `98e93ed`） | 通过 | `claude-opus-5-5-medium`：`APPROVE`（0 项 P0/P1 阻断问题；4 项 P2 优化已整改复测，2 项登记于 `P2/REVIEW.md`） | 主责团队 |
| P2-B01 + P2-T01～T05（Mac 全量构建/签名/单测/进程冒烟） | macOS 27.2.1（26B131）`arm64` | `98e93ed` | 通过 | `./test.sh` 全绿（含 `UITheme Swift tests passed`、`UITransition Swift tests passed`）；`./build.sh` 2.8.0 成功、`lipo`: `x86_64 arm64`、`codesign --verify --deep --strict` 退出码 0、DR 锚定 `subject.OU = R743M6RVJ8` 且不含 `cdhash`、`Resources/themes/` 仅含两份 `theme.json`；3 轮进程级 `MIDISPLAY_PREVIEW_UI_P2` 冒烟与 `UserDefaults` 零污染通过 | 主责团队 |
| P2 Windows 纯头文件 C++20 辅助复核 | macOS `clang++ -std=c++20 -Wall -Wextra -Werror -I windows` | `98e93ed` | 通过 | `windows/UIThemeEngine.h` + `windows/tests/UIThemeTests.cpp` 零警告通过 **3,382 条断言**（63 组件 TSV、5 合法包、14 场景 `expected-snapshots.json` 0 漂移、27 负例精确路径；绝不替代 Windows MSVC/WinUI 3 实机编译） | 主责团队 |
| P2-B02 + Windows WinUI 3 实机编译与运行 | Windows VS 2022 x64 实机 | `98e93ed` | 未运行 | 当前无 Windows 实机/SDK；需补跑 MSVC `/std:c++20 /EHsc /permissive- /utf-8 /W4` 编译 `UIThemeTests.cpp`、`UIThemeWinAdapter.h`、`UIBaseComponents.h` 与 `MonitorSwitch.vcxproj` | Windows 实机验收 |
| P2-T06 Mac 样件窗口人工 GUI 视觉验收 | macOS 27.2.1 桌面现场 | `98e93ed` | 未运行 | 已提供 `MIDISPLAY_PREVIEW_UI_P2=1` 零副作用一键启动命令，交由用户在桌面亲手把玩验收 | 用户 / 实机验收 |
