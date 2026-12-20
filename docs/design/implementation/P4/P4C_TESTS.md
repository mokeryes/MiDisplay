# P4c 阶段测试与实测边界报告（M6 `A01–A15` + M7 `S01–S11`）

- **被测代码提交**：`f7a382e`（`mission/372b-ui-p4c-audio-settings`，基线 `9301b91`）
- **测试环境**：macOS `arm64` 本地主机（Xcode Toolchain / `swiftc` / `clang++ -std=c++20`）
- **诚实原则**：本文档仅对**本机真实执行且通过**的自动化门禁标注通过；凡需 Windows 实机 MSVC/WinUI 3 SDK、双机实联跨机音频/媒体键/签名退化弹窗/真实覆盖升级或桌面交互式视觉手测的项目，一律诚实标注 **`未执行（需实机）`**。

---

## 1. 已在本机实跑通过的自动化门禁（`@ f7a382e`）

### 1.1 macOS 原生测试、通用构建与稳定签名（全部通过）

| 门禁项 | 执行命令 | 实测结果 | 关键证据 |
| --- | --- | --- | --- |
| 全量 Core & P4c 单元测试 | `./test.sh` | **通过**（退出码 0） | `UIP4AudioSettings Swift tests passed (212 assertions)`、`UIP3Shell Swift tests passed`、`UIP4DisplayLayout Swift tests passed`、`UIP4LinkKvmTransfer Swift tests passed`、`UITheme Swift tests passed`、`UITransition Swift tests passed`、`AudioMixerStateAndGainTests`（21/21）、`AudioHalLifecycleAndLoggingTests`（20/20）、`AudioMediaWireAndDspTests`（9/9）、`LocalSeamWarpAndDiagTests`（84/84）、`BundledAdb`（4/4）、`ZeroTccCalibrationWorkspace`（6/6）及 `main.swift` 全部 21 套件全绿 |
| 通用架构完整构建 | `./build.sh` | **通过**（退出码 0） | 产出 `build/MiDisplay.app`（版本 `2.8.0`，零编译告警），内置 `libmidisplay_aec3_arm64.a` + `libmidisplay_aec3_x86_64.a` 与 `themes/*/theme.json` |
| 通用架构核验 | `lipo -info build/MiDisplay.app/Contents/MacOS/MiDisplay` | **通过** | `Architectures in the fat file: build/MiDisplay.app/Contents/MacOS/MiDisplay are: x86_64 arm64` |
| 严格签名校验 | `codesign --verify --deep --strict build/MiDisplay.app` | **通过**（退出码 0） | 分层签名验证通过 |
| 稳定 DR 无 `cdhash` | `codesign -dr - build/MiDisplay.app` | **通过** | `designated => identifier "com.midisplay.app" and anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.1] /* exists */ and certificate leaf[subject.OU] = R743M6RVJ8`（**不含 `cdhash`**） |

### 1.2 Windows 纯 C++20 跨平台单测与静态红线门禁（在 macOS 上以 `clang++ -std=c++20 -Wall -Wextra -Werror` 实跑通过）

> 说明：以下 `clang++` 验证覆盖全部纯 C++20 状态机、Batch `255` 与按位回退、`A01` ↔ `D05` 互斥、4 DIP 调音块手势状态机、`Audio-05` 稳定身份路由、`Audio-06` G10 转盘隔离、`Audio-07` G03 稳定 `hostId` 麦分发、D14 插槽、`System-01..05` 策略与主题引擎，但**绝不替代** Windows 实机 MSVC + WinUI 3 全量编译。

| 门禁项 | 编译/检查命令 | 实测结果 | 关键证据 |
| --- | --- | --- | --- |
| P4c M6/M7 核心模型与状态机 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP4AudioSettingsTests.cpp` | **通过** | `UIP4AudioSettings tests passed (411 checks)` |
| P4a M1/M2 状态机与 Batch 255 回归 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP4DisplayLayoutTests.cpp` | **通过** | `UIP4DisplayLayout C++20 tests passed (330 checks)` |
| P4b M3/M4/M5 状态机与 Batch 255 回归 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP4LinkKvmTransferTests.cpp` | **通过** | `UIP4LinkKvmTransfer C++20 tests passed (290 checks)` |
| P3 壳与全 15 目标导航门控回归 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP3ShellTests.cpp` | **通过** | `UIP3Shell C++20 tests passed (478 checks)` |
| P2 主题引擎回归 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIThemeTests.cpp` | **通过** | `UITheme Windows C++20 engine tests passed (3391 assertions)` |
| `.vcxproj` XML 与静态红线核查 | `xmllint --noout windows/MonitorSwitch.vcxproj` + 静态 grep/Python + `git diff --check` | **通过** | XML 校验通过；`core-rs/`、`TrayProtocol.h`、`TrayHost.cpp`、`MiDisplayInputService.vcxproj` 0 改动；0 `#0071E3`/`#007AFF`；0 Emoji；WinUI 新增文件 0 裸 `[this]`；全部 12 个 WinUI 页面类 `m_alive` 声明严格先于 `m_impl`/`m_root` |

---

## 2. 未执行项目清单（`未执行（需实机）`）

以下项目依赖 Windows 实机 MSVC/WinUI 3 SDK、双机局域网真实音频硬件/媒体键/系统权限或交互式 GUI 视觉手测，**未在本批次执行**，须在 Windows 实机或 P5 真机联调阶段补跑：

| 类别 | 项目 / 场景 | 当前状态 | 阻塞原因与实机验证命令 / 步骤 |
| --- | --- | --- | --- |
| Windows 编译门禁 | `MonitorSwitch.vcxproj`（含 `UIP4AudioPage.cpp`、`UIP4SystemSettingsPages.cpp`、`UIP3QuickPanel.cpp`、`UIP3ControlCenterWindow.cpp`、`UIP4DisplayPage.cpp`、`App.cpp` 及既有 P4a/P4b 页面） | **`未执行（需实机）`** | macOS 无 MSVC / WinUI 3 SDK；需在 Windows VS 2022 / `windows-2022` 运行 `.\windows\build.ps1`（`Release \| x64`） |
| Windows Win32 单测 | `UITransitionTests.cpp`、`HotkeyAndScreenOffTests.cpp`（链接 `GlobalHotkeys.cpp`）、`AudioMixerTests.cpp`、`LoggerAndUpdaterTests.cpp`、`StartupTests`、`VolumeTests`、`InputServiceTests` | **`未执行（需实机）`** | 依赖 `<windows.h>` / WinHTTP / WinRT / 注册表，需在 Windows 实机以 MSVC `/std:c++20 /EHsc /permissive- /utf-8 /W4` 编译运行 |
| Windows 托盘内存门禁 | `TrayMemory.ps1`（`< 15 MiB` 私有工作集）与新旧壳切换跨进程握手 | **`未执行（需实机）`** | 需 Windows 实机验证 `MIDISPLAY_UI_NEW=1` 与 `MIDISPLAY_LEGACY_UI=1` 托盘私有工作集 |
| M6 音频真机联调（`T11`/`T12`/`TH07`） | 4pt/DIP 调音块横拖/回原点/失焦、三视图切换零中断、触点矩阵跨机接线、转盘旋转与双窗独立焦点、麦克风采集与掉线不自动改派、AEC 外放/耳机切换、虚拟麦驱动重检、耳机物理拔出防外放静音与 HUD 只读提示、`A01` 隐藏恢复 `D05` 实机交互 | **`未执行（需实机）`** | 需真实音频硬件（耳机/扬声器/麦克风）与 Mac + Windows 双机联调 |
| M7 系统设置与更新真机联调（`T04`/`T07`/`T14`） | macOS 27+「设备控制和数据访问」/本地网络/蓝牙授权返回轮询、登录自启与 Dock 显隐、固定外接屏拔插不静默替换、Windows 亮度加/减热键录制（`S05`）与 `K02`/800ms 3×Esc 互不干扰、真实 F1/F2 长按停 1 → 松手长按 3 秒熄屏 → 唤醒至 10、隔离环境真实更新下载/SHA-256/`codesign` 校验/签名退化原生弹窗（`S10`）/退出恢复软断开屏覆盖升级、日志导出取消/失败与二次确认清空 | **`未执行（需实机）`** | 需双端实机键盘/权限/网络/隔离安装环境手测；macOS 本机可先用以下命令零配置污染试玩全 15 页与回退路径：<br>`MIDISPLAY_UI_NEW=1 MIDISPLAY_UI_THEME_ID=liquid-glass ./build/MiDisplay.app/Contents/MacOS/MiDisplay`<br>`MIDISPLAY_UI_NEW=1 MIDISPLAY_UI_THEME_ID=hybrid-neumorphism MIDISPLAY_UI_APPEARANCE=dark ./build/MiDisplay.app/Contents/MacOS/MiDisplay`<br>`MIDISPLAY_UI_NEW=1 MIDISPLAY_UI_BATCHES=63 ./build/MiDisplay.app/Contents/MacOS/MiDisplay`<br>`MIDISPLAY_LEGACY_UI=1 ./build/MiDisplay.app/Contents/MacOS/MiDisplay` |
