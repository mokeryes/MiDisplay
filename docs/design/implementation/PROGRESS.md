# 工程进度

当前状态：**P4b 双端 M3 设备连接（`N01–N08` / `Peer-01`–`03`）、M4 键鼠共享（`K01–K08` / `Peer-04`–`07`）与 M5 剪贴板/文件传输（`C01–C04`、`F01–F08` / `File-01`–`07`）28 项功能全量迁移代码（`bd4a8f7`）、双路 L4 Carbon High 独立审计（Mac 2 P0/5 P1 与 Win 2 P0/4 P1 全部清零 + 5 项 P2 整改）与 macOS 全量单测/通用构建/稳定签名及 Windows 纯 C++20 跨平台单测已达标**，准备落盘集成分支 `feat/ui-refactor` 自动串联 P4c（严禁触碰 `dev`/`main`）；Windows 实机 MSVC/WinUI 3 编译运行（含 `< 15 MiB` 托盘内存）与双机真机协同/KVM/文件传输手测诚实标注为 `未执行（需实机）`。

| 阶段 | 现状 | 下一项证据 |
| --- | --- | --- |
| P0 | G01–G12 已整理，R01–R05 未在 P1 内替代 | [实机基线](../P0_BASELINE.md) 分平台保留结果 |
| P1-01～03 | 已修复 Q3/N2 并经 Mac 单测与 C++20 辅助复核通过 | Windows 实机 `UITransitionTests.cpp` 复跑 |
| P1-04～06 | 已修复 Q1/Q2/N4（`maxHistory = 64`、单调 `token`、历史退化跳重原子提交） | Windows 实机 `CheckObservers()` / `CheckNavigation()` 复跑 |
| P1-07～08 | 已修复 Q4/Q5（`ControllerKey + weak`、`WM_NCDESTROY`、`"previous": null`、4096/4097 边界）与夹具解析；Mac 隔离 `UserDefaults` 验证通过 | Windows 实机 `CheckPreferences()`（WinRT JSON + 注册表）、`W01–W02` 跨进程握手与重连 |
| P1-09 | Mac 3 轮进程级环境变量子进程实测通过；默认关闭路径与 `TrayProtocol.h` 零改动 | 双端完整应用冷启 GUI `N01–N04` 与 Mac 第二台外接屏热插拔实测 |
| P1-10 | **macOS `B02` 通过**（版本 `2.8.0`、`x86_64 arm64`、稳定签名无 `cdhash`）；L4 `claude-opus-5-5-medium` 审校 **`APPROVE`** | Windows 实机 `B01`（MSVC `/std:c++20 /W4` + `msbuild Release x64` + `TrayMemory.ps1` 含 N5 `< 15 MiB`） |
| P2 | 已落盘 `feat/ui-refactor`（`002a69d`）；L4 `claude-opus-5-5-medium` 审校 **`APPROVE`**（0 P0/P1）；双端引擎与共享夹具 0 漂移 | Windows 实机 MSVC/WinUI 3 编译运行与 Mac 样件窗实机手测（见 `P2/TESTS.md`） |
| P3 | 已落盘 `feat/ui-refactor`（`0ce1df8`）；`Shell-01`–`Shell-07` + 首条亮度闭环 + N1/N3 根修落地；L4 审校 2 P0 / 8 P1 / 7 P2 全部清零 | 待 Windows 实机 MSVC/WinUI 3 编译与 `TrayMemory.ps1` 及双端真机 GUI/热插拔手测（见 `P3/TESTS.md`） |
| P4a | 已落盘 `feat/ui-refactor`（`794fc26`）；M1（`D01–D27` / `Display-01`–`11`）+ M2（`L01–L09` / `Layout-01`–`05`）双端全量落地；双路 L4 Opus 审校 0 P0 / 10 P1 全部清零 | 待 Windows 实机 MSVC/WinUI 3 编译、`TrayMemory.ps1` 及双端真机 DDC/热插拔/双主题手测（见 `P4/P4A_TESTS.md`） |
| P4b | **代码与 Mac/C++20 门禁已通过（`bd4a8f7`）**；M3（`N01–N08`）+ M4（`K01–K08`）+ M5（`C01–C04`/`F01–F08`）28 项功能与 `Peer-01..07`/`File-01..07` 双端全量落地；双路 L4 Carbon High 审计 4 P0 / 9 P1 全部清零 | 落盘 `feat/ui-refactor` 自动串联 P4c；待 Windows 实机 MSVC/WinUI 3 编译、`TrayMemory.ps1` 及双机真机协同/KVM/传输手测（见 `P4/P4B_TESTS.md`） |
| P4c–P5 | 排队串联中（P4c 挂载于 P4b 合入 `feat/ui-refactor` 后自动拉起） | P4b 落盘 `feat/ui-refactor` 后自动拉起 P4c |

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
| P3 双端原生壳（`Shell-01`–`Shell-07`）、首条亮度闭环与 N1/N3 根修 | macOS / Windows 源码 | `1f1ba3a`（基线 `002a69d`） | 通过 | `git diff --shortstat 002a69d..1f1ba3a`：35 files, +12705/-115；`git diff --check` 零问题；`core-rs/` 与默认旧启动路径零改动 | 主责团队 |
| P3 L4 独立只读审校与 Wave 4 全面清零 | detached HEAD（`fb057a1`）→ 修复（`1f1ba3a`） | `1f1ba3a` | 通过 | `gemini-4-neon-high`（`3p` 红区切换）检出 2 P0（Win 跨进程目标身份亮度写入竞态、WinUI 回调 UAF）、8 P1、7 P2；全部 17 项已在 `a6ffb27` / `bfff981` 清零并经回归验证（见 `P3/REVIEW.md`） | 主责团队 |
| P3-B01 + Mac 全量单测/通用构建/稳定签名 | macOS 27.2.1 `arm64` | `1f1ba3a` | 通过 | `./test.sh` 全绿（含 `UIP3Shell Swift tests passed`、`UITheme Swift tests passed`、`UITransition Swift tests passed`）；`./build.sh` 2.8.0 成功、`lipo`: `x86_64 arm64`、`codesign --verify --deep --strict` 退出码 0、DR 锚定 `subject.OU = R743M6RVJ8` 且不含 `cdhash` | 主责团队 |
| P3 Windows 纯头文件 C++20 辅助复核（含 N1/N3/P0-1/Shell） | macOS `clang++ -std=c++20 -Wall -Wextra -Werror -I windows` | `1f1ba3a` | 通过 | `UIThemeTests.cpp` 零警告通过 **3,391 assertions**；`UIP3ShellTests.cpp` 零警告通过 **404 checks**；`MonitorSwitch.vcxproj` XML 校验通过，静态红线扫描 0 违规（不替代 Windows MSVC/WinUI 3 实机编译） | 主责团队 |
| P3-B02 + Windows 实机 MSVC/WinUI 3 编译与 `TrayMemory.ps1` | Windows VS 2022 x64 实机 | `1f1ba3a` | 未运行 | 未执行（需实机）：当前无 Windows 实机/SDK，需补跑 MSVC 全量编译、`UITransitionTests.cpp` 与 `< 15 MiB` 托盘内存门禁 | Windows 实机验收 |
| P3 双端真机 GUI 与热插拔场景（`T01`/`T02`/`T03`/`T13`/`T15`/`TH01–04`） | macOS / Windows 桌面现场 | `1f1ba3a` | 未运行 | 未执行（需实机）：纯状态机与契约已由自动化单测覆盖，物理拔屏热插拔、屏幕阅读器与双主题真机视觉观感待实机手测（见 `P3/TESTS.md`） | 用户 / 实机验收 |
| P4a M1（`D01–D27` / `Display-01`–`11`）+ M2（`L01–L09` / `Layout-01`–`05`）双端全迁移 | macOS / Windows 源码 | `df92137`（基线 `0ce1df8`） | 通过 | `git diff --shortstat 0ce1df8..df92137`：41 files, +22129/-1019；`git diff --check` 零问题；`core-rs/`、禁用蓝、Emoji 零命中；默认旧启动与 `MIDISPLAY_LEGACY_UI=1` 零破坏 | 主责团队 |
| P4a 双路 L4 Opus 独立只读审计与 Wave 4 全面清零 | detached HEAD（`5402c4a`）→ 修复（`df92137`） | `df92137` | 通过 | `claude-opus-5-5-medium` 分端审计：Windows 端 `0 P0 / 0 P1 / 10 P2`（整改 7 项高价值 P2 落地 `29aba8b`）；macOS 端 `0 P0 / 10 P1 / 14 P2`（全部 10 项 P1 + 5 项关键 P2 与回归单测落地 `46873f8`，见 `P4/P4A_REVIEW.md`） | 主责团队 |
| P4a Mac 全量单测、通用架构构建与稳定签名 | macOS `arm64` | `df92137` | 通过 | `./test.sh` 全绿（含 `UIP4DisplayLayout Swift tests passed`、`UIP3Shell`、`UITheme`、`UITransition`、`LocalSeamWarpAndDiagTests: 84 passed`、`ZeroTccCalibrationWorkspace: 6 passed`）；`./build.sh` 2.8.0 成功、`lipo`: `x86_64 arm64`、`codesign --verify --deep --strict` 退出码 0、DR 锚定 `subject.OU = R743M6RVJ8` 且不含 `cdhash` | 主责团队 |
| P4a Windows 纯 C++20 跨平台单测与静态红线 | macOS `clang++ -std=c++20 -Wall -Wextra -Werror -I windows` | `df92137` | 通过 | `UIP4DisplayLayoutTests`（327 checks）、`UIP3ShellTests`（422 checks）、`UIThemeTests`（3391 assertions）、`DdcTests`（11/11）、`PanelPlacementTests` 零警告全绿；`MonitorSwitch.vcxproj` XML 通过、`TrayHost.cpp` 与 WinUI 裸 `[this]` 0 违规（不替代 Windows MSVC/WinUI 3 实机编译） | 主责团队 |
| P4a Windows 实机 MSVC/WinUI 3 编译与 `TrayMemory.ps1` | Windows VS 2022 x64 实机 | `df92137` | 未运行 | 未执行（需实机）：当前无 Windows 实机/SDK，需补跑 `windows/build.ps1`、`UITransitionTests.cpp`、`SystemDisplayTests.cpp` 等 Win32 单测与 `< 15 MiB` 托盘内存门禁（见 `P4/P4A_TESTS.md`） | Windows 实机验收 |
| P4a 双端真机 DDC/热插拔/校准/双主题 GUI 验收（`T02`/`T03`/`T05`/`T08`/`T15`/`TH06`） | macOS / Windows 桌面现场 | `df92137` | 未运行 | 未执行（需实机）：纯状态机、G01 安全端口学习与 T05 单次 `Esc` 契约已由自动化单测覆盖，真机物理 DDC/拔屏/实屏标尺与双主题视觉观感待实机手测（见 `P4/P4A_TESTS.md`） | 用户 / 实机验收 |
| P4b M3（`N01–N08`）+ M4（`K01–K08`）+ M5（`C01–C04`/`F01–F08`）双端 28 项功能全迁移 | macOS / Windows 源码 | `bd4a8f7`（基线 `794fc26`） | 通过 | `git diff --shortstat 794fc26..bd4a8f7`：44 files, +14017/-324；`git diff --check` 零问题；`core-rs/`、`MiDisplayInputService.vcxproj`、`TrayProtocol.h` 零改动；默认批次推进至 `63` 且保留 `MIDISPLAY_LEGACY_UI=1` 与按位回退 | 主责团队 |
| P4b 双路 L4 独立只读审计与 Wave 4 全面清零 | detached HEAD（`6df081b`）→ 修复（`bd4a8f7`） | `bd4a8f7` | 通过 | `gemini-4-carbon-high`（`3p` 红区跨家族异构审计）分端检出：Mac `2 P0 / 5 P1 / 3 P2`（`96a1cb7` 全部 P0/P1 + 2 P2 清零），Win `2 P0 / 4 P1 / 3 P2`（`693bc79` 全部 P0/P1/P2 清零并补 C++20 单测，见 `P4/P4B_REVIEW.md`） | 主责团队 |
| P4b Mac 全量单测、通用架构构建与稳定签名 | macOS `arm64` | `bd4a8f7` | 通过 | `./test.sh` 全绿（含 `UIP4LinkKvmTransfer Swift tests passed`、`UIP4DisplayLayout`、`UIP3Shell`、`UITheme`、`UITransition` 等）；`./build.sh` 2.8.0 零告警成功、`lipo`: `x86_64 arm64`、`codesign --verify --deep --strict` 退出码 0、DR 锚定 `subject.OU = R743M6RVJ8` 且不含 `cdhash` | 主责团队 |
| P4b Windows 纯 C++20 跨平台单测与静态红线 | macOS `clang++ -std=c++20 -Wall -Wextra -Werror -I windows` | `bd4a8f7` | 通过 | `UIP4LinkKvmTransferTests`（283 checks）、`UIP4DisplayLayoutTests`（323 checks）、`UIP3ShellTests`（446 checks）、`UIThemeTests`（3391 assertions）零警告全绿；`TransferCapsuleHud.cpp` & `CursorPortalOverlay.cpp` 语法校验零警告；`xmllint` 校验 `.vcxproj` 通过、`TrayHost.cpp` 与 WinUI 裸 `[this]` 0 违规（不替代 Windows MSVC/WinUI 3 实机编译） | 主责团队 |
| P4b Windows 实机 MSVC/WinUI 3 编译与 `TrayMemory.ps1` | Windows VS 2022 x64 实机 | `bd4a8f7` | 未运行 | 未执行（需实机）：当前无 Windows 实机/SDK，需补跑 `windows/build.ps1`、Win32 单测（`UITransitionTests`/`PeerTests`/`SoftKvmTests`/`ClipboardAndFileSyncTests`/`InputServiceTests`）与 `< 15 MiB` 托盘内存门禁（见 `P4/P4B_TESTS.md`） | Windows 实机验收 |
| P4b 双机真机协同/KVM/传输与双主题 GUI 验收（`T04`/`T06`/`T08`/`T09`/`T10`/`T14`/`TH06`/`TH07`） | macOS + Windows 双机现场 | `bd4a8f7` | 未运行 | 未执行（需实机）：纯状态机、800ms 三连 `Esc` 尾窗、主机切换防串台与胶囊按下锁定已由自动化单测覆盖，双机实联跨屏、拖放、防火墙、输入服务与双主题观感待实机手测（见 `P4/P4B_TESTS.md`） | 用户 / 实机验收 |
