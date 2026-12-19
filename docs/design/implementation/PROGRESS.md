# 工程进度

当前状态：**P1 代码修复（`ba5640d`、`c32db9b`，已合入 `codex/ui-p1` HEAD `a9d56e3`）、L4 独立异构审校（`APPROVE`，0 项 P0/P1 问题）与 macOS 构建/签名/自动化门禁已达标**；Windows 实机 MSVC/`TrayMemory.ps1`/`W02`/`N01–N04` 与 Mac 交互式 GUI/外接屏热插拔 `N01–N04` 诚实保持未运行状态，待用户验收流程安排补测后决定合入 `dev` 及启动 P2。

| 阶段 | 现状 | 下一项证据 |
| --- | --- | --- |
| P0 | G01–G12 已整理，R01–R05 未在 P1 内替代 | [实机基线](../P0_BASELINE.md) 分平台保留结果 |
| P1-01～03 | 已修复 Q3/N2 并经 Mac 单测与 C++20 辅助复核通过 | Windows 实机 `UITransitionTests.cpp` 复跑 |
| P1-04～06 | 已修复 Q1/Q2/N4（`maxHistory = 64`、单调 `token`、历史退化跳重原子提交） | Windows 实机 `CheckObservers()` / `CheckNavigation()` 复跑 |
| P1-07～08 | 已修复 Q4/Q5（`ControllerKey + weak`、`WM_NCDESTROY`、`"previous": null`、4096/4097 边界）与夹具解析；Mac 隔离 `UserDefaults` 验证通过 | Windows 实机 `CheckPreferences()`（WinRT JSON + 注册表）、`W01–W02` 跨进程握手与重连 |
| P1-09 | Mac 3 轮进程级环境变量子进程实测通过；默认关闭路径与 `TrayProtocol.h` 零改动 | 双端完整应用冷启 GUI `N01–N04` 与 Mac 第二台外接屏热插拔实测 |
| P1-10 | **macOS `B02` 通过**（版本 `2.8.0`、`x86_64 arm64`、稳定签名无 `cdhash`）；L4 `claude-opus-5-5-medium` 审校 **`APPROVE`** | Windows 实机 `B01`（MSVC `/std:c++20 /W4` + `msbuild Release x64` + `TrayMemory.ps1` 含 N5 `< 15 MiB`） |
| P2–P7 | 未启动 | **前置条件**：用户验收 `origin/codex/ui-p1`、完成上述关键实机补测（至少含 `B01`/`W02`/N5 与双端冷启抽验）后再合入 `dev` 启动 P2（N6 已按 `D14` 预留远期插槽） |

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
| P0 基线 R01–R05 | 双端实机 | 基线 `48eb52a` | 未运行 | P1 不替代 P0 独立基线，继续在 `docs/design/P0_BASELINE.md` 跟踪 | 用户 / 实机验收 |
