# P2 验收清单

本轮实测环境：**macOS 27.2.1（Build 26B131，Apple Silicon `arm64`）**，被测代码提交：**`98e93ed`**（基线 `codex/ui-p1` = `8fcfe35`）。严格遵循诚实口径：仅勾选**完整运行并通过**的条目；受当前无 Windows 实机/SDK 或人工 GUI 手测限制的条目保持未勾选并逐项如实记录三层状态：

1. **macOS 本机已运行且通过**
2. **Windows 纯头文件 C++20 核心逻辑 Mac 侧辅助复核（绝不替代 Windows MSVC/WinUI 3 实机编译与运行）**
3. **受环境限制未运行（需 Windows 实机 / 人工 GUI 验收补测）**

## 实测分层汇总

| 层级 | 范围 | 结果与关键证据 |
| --- | --- | --- |
| macOS 本机已运行且通过 | `./test.sh`、`./build.sh`（通用架构 + 分层签名 + 主题打包）、3 轮进程级 `MIDISPLAY_PREVIEW_UI_P2` 与 `UserDefaults` 零污染冒烟 | `./test.sh` 全绿（含 `UITheme Swift tests passed`、`UITransition Swift tests passed`、`LocalSeamWarpAndDiagTests: 84 passed`、`AudioMixerStateAndGainTests: 21 passed`、`AudioHalLifecycleAndLoggingTests: 20 passed`、`AudioMediaWireAndDspTests: 9 passed`、`BundledAdb: 4 passed`、`ZeroTccCalibrationWorkspace: 6 passed`）；`./build.sh` 版本 `2.8.0` 通过，`lipo` 为 `x86_64 arm64`，`codesign --verify --deep --strict` 通过，DR 锚定 `subject.OU = R743M6RVJ8` 且**不含 `cdhash`**；`build/MiDisplay.app/Contents/Resources/themes/` 仅含两份 `theme.json`（不含 `DESIGN.md`） |
| Windows Mac 侧辅助复核（不替代 MSVC `B01`） | `windows/UIThemeEngine.h` + `windows/tests/UIThemeTests.cpp` 纯标准 C++20 引擎与共享夹具对齐；`UIThemeWinAdapter.h`、`UIBaseComponents.h`、`MonitorSwitch.vcxproj` 静态核查 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIThemeTests.cpp` 零警告通过并运行 **3,382 条断言**（`UITheme Windows C++20 engine tests passed (3382 assertions)`，覆盖 63 组件 TSV、5 份合法包、14 场景 `expected-snapshots.json` 0 漂移、27 个负例精确路径、Coordinator 事务、D14 插槽与 Base-02/04/06 状态机）；`UIThemeWinAdapter.h`/`UIBaseComponents.h` 另经 Wave 2 Clang WinRT stub 编译与 L4 静态审查无宏冲突，**绝不冒充 Windows MSVC/WinUI 3 实机编译通过** |
| 受环境限制未运行（需实机/人工补测） | Windows 实机 MSVC `/std:c++20 /EHsc /permissive- /utf-8 /W4` 编译 `UIThemeTests.cpp` 与 `MonitorSwitch.vcxproj`（含 `UIThemeWinAdapter.h` / `UIBaseComponents.h` 实编与 WinUI 3 运行）；Mac 交互式人工手测 `MIDISPLAY_PREVIEW_UI_P2=1` 样件窗口视觉观感 | 当前无 Windows 实机与 Windows App SDK；Mac 样件窗口交由用户通过一行启动命令在真实桌面亲手把玩验收 |

## 构建与签名门禁

- [x] **P2-B01（macOS 构建、签名与资源打包）**：在 macOS 27.2.1 (`arm64`) 上对提交 `98e93ed` 执行完整构建与签名校验全部通过：
  - `./test.sh`：退出码 `0`，确认 `UITheme Swift tests passed` 与全部既有 Core 测试通过。
  - `./build.sh`：退出码 `0`（版本 `2.8.0`，覆盖 `UITheme*.swift`、`UIBaseComponents.swift`、`UIThemeGalleryWindow.swift` 与 `MonitorSwitchApp.swift` 零报错）。
  - `lipo -archs build/MiDisplay.app/Contents/MacOS/MiDisplay`：`x86_64 arm64`。
  - `codesign --verify --deep --strict build/MiDisplay.app`：退出码 `0`（`CODESIGN_VERIFY_OK`）。
  - `codesign -dr - build/MiDisplay.app`：`designated => identifier "com.midisplay.app" and anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.1] /* exists */ and certificate leaf[subject.OU] = R743M6RVJ8`（**不含 `cdhash`**）。
  - `find build/MiDisplay.app/Contents/Resources/themes -type f | sort`：仅产出 `hybrid-neumorphism/theme.json` 与 `liquid-glass/theme.json`（不含 `DESIGN.md`、无符号链接或可执行位文件）。
- [ ] **P2-B02（Windows 实机 MSVC / WinUI 3 构建与测试）**：
  - **状态：未运行（受当前 Mac 环境限制，待 Windows 实机补测）**。
  - 需在 Windows VS 2022 x64 Native Tools 补跑：
    ```bat
    cl /nologo /std:c++20 /EHsc /permissive- /utf-8 /W4 /I windows /Fo:windows\build\P2\UIThemeTests.obj /Fe:windows\build\P2\UIThemeTests.exe windows\tests\UIThemeTests.cpp
    windows\build\P2\UIThemeTests.exe
    msbuild windows\MonitorSwitch.vcxproj /m:3 /p:Configuration=Release /p:Platform=x64 /p:OutDir=%CD%\windows\build\P2\
    ```
  - **辅助复核（不替代本项）**：Mac 侧 `clang++ -std=c++20 -Wall -Wextra -Werror -I windows` 对纯头文件 `UIThemeEngine.h` + `UIThemeTests.cpp` 零警告通过（3,382 assertions）。

## 双端主题引擎与共享夹具验收

- [x] **P2-T01（63 组件 × 13 样式组 × 15 部位注册表对齐）**：
  - Swift（`UIThemeTests.swift`）与 C++20（`UIThemeTests.cpp`）均严格解析 `tests/ui-theme/components-registry.tsv`（63 行），逐行验证 `component_id`、`group`、`open_slots` 100% 一致。
- [x] **P2-T02（合法主题包与内置默认 0 漂移对齐）**：
  - `themes/liquid-glass/theme.json`、`themes/hybrid-neumorphism/theme.json` 以及 `tests/ui-theme/valid/{liquid-glass,hybrid-neumorphism,quiet-ink,source-space,zero-values}.json` 双端解析通过；
  - 磁盘 `themes/*.json` 与编译期内置定义在 5 种环境（light / dark / highContrast / reduceTransparency / reduceMotion）下 23 色 × 21 公共变量 × 9 核心组件 0 差异；
  - `tests/ui-theme/valid/expected-snapshots.json` 全部 14 场景（含 `quiet-ink`、`Display-04` vs `Base-05`、数值 `0` 保留、`motion.transition` 保存值 `160` vs 生效值 `0`、嵌套圆角下限 `0`、`disabled` 屏蔽 `hover/pressed/dragging`、RGBA↔ARGB32）双端 0 漂移通过。
- [x] **P2-T03（27 个负例拒绝与精确字段路径）**：
  - `tests/ui-theme/invalid/manifest.tsv` 全部 27 个负例（含 `schemaVersion` 0/2、非法 ID、保留 ID `liquid-glass`、非法 semver、缺 locale、标签注入、未知字段、重复 JSON 键、`null`、越界字号/间距/圆角/动效、跨类型引用、禁色 `#0071E3`、未授权信号色、越出组白名单、状态改几何、路径穿越 `../`、dark-only 非法色、空 recipe 等）双端全部拒绝，且 27/27 返回精确 `error.path`。
- [x] **P2-T04（协调器状态分离、隔离预览、回退与 D14 插槽）**：
  - 双端单测验证 `selection`/`active`/`pending`/`lastCommitted`/`preview` 分离、乱序旧序号丢弃、交互中安全时机推迟与取消、损坏候选不覆盖 `active`、持久化失败回滚、`restoreDefault` 保留辅助功能偏好、零 IO 最小单色保底、D14 多节点/音频同步/Agent 徽章插槽，以及 `Base-02`/`Base-04`/`Base-06` 纯逻辑状态机。
- [x] **P2-T05（Mac 进程级隔离预览环境变量与 `UserDefaults` 零污染）**：
  - 3 轮独立子进程实跑验证：`MIDISPLAY_PREVIEW_UI_P2` 未设置 → `false`、`=0` → `false`、`=1` → `true`；预览切换 + 损坏候选 `schema-future.json` 拒绝后隔离域与本机真实 `com.midisplay.app` 的 `MiDisplay.UI.ThemeRecord` 均零写入、零污染。
- [ ] **P2-T06（Mac 原生双主题样件窗口人工视觉验收 & Windows 四类样件实机渲染验收）**：
  - **状态：待人工实机验收**。
  - macOS 本地一键启动原生隔离双主题预览窗命令（无需卸载或停止现有业务实例，零偏好写入、零设备/音频/网络副作用）：
    ```sh
    MIDISPLAY_PREVIEW_UI_P2=1 /Users/moker/Projects/.worktrees/MiDisplay/fe99-ui-p2-theme-base/_mission/build/MiDisplay.app/Contents/MacOS/MiDisplay
    ```
  - 重点手测项：切换 `Liquid Glass` / `Hybrid Neumorphism` / `最小单色保底`、点击「模拟损坏候选拦截」、切换浅深色与「减少透明度 / 减少动态效果 / 高对比度 / 关闭阴影对照」、检验全部 `Base-01`–`Base-12` 交互及 `Base-11` 进度条在混合新拟态下保持平面清晰。
