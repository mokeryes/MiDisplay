# P4a 阶段测试与实测边界报告（M1 `D01–D27` + M2 `L01–L09`）

- **被测代码提交**：`df92137`（`mission/63a8-ui-p4a-display-layout`，基线 `0ce1df8`）
- **测试环境**：macOS `arm64` 本地主机（Xcode Toolchain / `swiftc` / `clang++ -std=c++20`）
- **诚实原则**：本文档仅对**本机真实执行且通过**的项目打勾；任何需要 Windows 实机 MSVC/WinUI 3 SDK、真机物理 DDC 显示器硬件、多屏热插拔或交互式 GUI 视觉手测的项目一律诚实标注 **`未执行（需实机）`**。

---

## 1. 已在本机实跑通过的自动化门禁

### 1.1 macOS 原生测试、通用构建与稳定签名（全部通过）

| 门禁项 | 执行命令 | 实测结果 | 关键证据 |
| --- | --- | --- | --- |
| 全量 Core & P4a 单元测试 | `./test.sh` | **通过**（退出码 0） | `UIP4DisplayLayout Swift tests passed`、`UIP3Shell Swift tests passed`、`UITheme Swift tests passed`、`UITransition Swift tests passed`、`LocalSeamWarpAndDiagTests: 84 passed`、`ZeroTccCalibrationWorkspace: 6 passed` 及全部 DDC/BLE/Audio/Topology/DisplayPower 套件全绿 |
| 通用架构完整构建 | `./build.sh` | **通过**（退出码 0） | 产出 `build/MiDisplay.app`（版本 `2.8.0`），内置 `libmidisplay_aec3_arm64.a` + `libmidisplay_aec3_x86_64.a` 与 `themes/*/theme.json` |
| 通用架构核验 | `lipo -info build/MiDisplay.app/Contents/MacOS/MiDisplay` | **通过** | `Architectures in the fat file ... are: x86_64 arm64` |
| 严格签名校验 | `codesign --verify --deep --strict build/MiDisplay.app` | **通过**（退出码 0） | 分层签名通过 |
| 稳定 DR 无 `cdhash` | `codesign -dr - build/MiDisplay.app` | **通过** | `designated => identifier "com.midisplay.app" and anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.1] /* exists */ and certificate leaf[subject.OU] = R743M6RVJ8`（**不含 `cdhash`**） |

### 1.2 Windows 纯 C++20 跨平台单测与静态红线门禁（在 macOS 上以 `clang++ -std=c++20 -Wall -Wextra -Werror` 实跑通过）

> 说明：以下 `clang++` 验证覆盖全部纯 C++20 状态机、投影、G01 安全端口学习、T05 单次 `Esc`、主题引擎与 DDC 协议逻辑，但**绝不替代** Windows 实机 MSVC + WinUI 3 全量编译。

| 门禁项 | 编译/检查命令 | 实测结果 | 关键证据 |
| --- | --- | --- | --- |
| P4a M1/M2 状态机与布局模型 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP4DisplayLayoutTests.cpp` | **通过** | `UIP4DisplayLayout C++20 tests passed (327 checks)` |
| P3 壳与 Batch 2 / `L09` 路由 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP3ShellTests.cpp` | **通过** | `UIP3Shell C++20 tests passed (422 checks)` |
| P2 主题引擎回归 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIThemeTests.cpp` | **通过** | `UITheme Windows C++20 engine tests passed (3391 assertions)` |
| DDC 协议与 16-bit / `0xF4` 回归 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/DdcTests.cpp` | **通过** | `11/11 通过` |
| 面板定位回归 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/PanelPlacementTests.cpp` | **通过** | `7 base cases + 8 near-point cases + PlaceMenu passed` |
| `.vcxproj` XML 与静态红线 | Python XML 解析 + `grep` 审计 + `git diff --check` | **通过** | `VCXPROJ_XML_OK`、`core-rs/` 0 改动、0 `#0071E3`/`#007AFF`、0 Emoji、`TrayHost.cpp` 0 违规头/命令、WinUI 文件 0 裸 `[this]` |

---

## 2. 未执行项目清单（`未执行（需实机）`）

以下项目因当前处于无 Windows SDK/MSVC 的 macOS 环境或需要真机物理显示器硬件与交互式桌面人工手测，**未在本批次执行**，须在后续实机验收或云端 `windows-2022` 构建中补跑：

| 类别 | 项目 / 场景 | 当前状态 | 阻塞原因与实机验证命令 / 步骤 |
| --- | --- | --- | --- |
| Windows 编译门禁 | `MonitorSwitch.vcxproj`（含 `UIP4DisplayPage.cpp`、`UIP4LayoutPage.cpp`、`UIP3QuickPanel.cpp`、`UIP3ControlCenterWindow.cpp`、`App.cpp`、`TrayHost.cpp`、`AppState.cpp`、`VolumeHud.cpp`、`ScreenCalibrationOverlay.cpp`） | **`未执行（需实机）`** | macOS 无 MSVC / WinUI 3 SDK；需在 Windows VS 2022 / `windows-2022` 运行 `.\windows\build.ps1`（`Release \| x64`） |
| Windows Win32 单测 | `UITransitionTests.cpp`、`SystemDisplayTests.cpp`、`OffHostDisconnectTests.cpp`、`PeerTests.cpp`、`HotkeyAndScreenOffTests.cpp`、`StartupTests`、`VolumeTests` | **`未执行（需实机）`** | 依赖 `<windows.h>` / WinRT / Advapi32，需在 Windows 实机使用 `cl /nologo /std:c++20 /EHsc /permissive- /utf-8 /W4 /I windows ...` 编译运行 |
| Windows 托盘内存门禁 | `TrayMemory.ps1`（`< 15 MiB` 私有工作集）与新旧壳切换跨进程握手 | **`未执行（需实机）`** | 需 Windows 实机运行 `MIDISPLAY_UI_NEW=1` 与 `MIDISPLAY_LEGACY_UI=1` 对比验证 |
| 真机 DDC / 智能屏硬件 | `T02`（真实 DDC/智能屏亮度、对比度、音量、画面/控光、输入切源）、`T03`（物理外接屏拔插/同名替换身份锁）、`D10/D11`（软断开与 Mac 拓扑重建）、`D16–D22`（真实局域网 ADB/BLE 部署与外部 `midisplay://` 链接）、`G01`/`D26`（真实 DDC 显示器安全试切与超时回退） | **`未执行（需实机）`** | 需物理连接多台真实 DDC / 小米智能显示器进行实机验证 |
| 真机排列、校准与双主题 GUI | `T05`（实屏标尺拖拽 + 单次 `Esc` 保留已提交坐标 + 混合 DPI/旋转 + 热插拔清理）、`T15`（双端画布与物理尺寸跨屏）、`TH06`（`liquid-glass` 与 `hybrid-neumorphism` 浅/深色、高对比度与降低透明度视觉验收）、`L05` 识别卡与 `L09` 协同跳转、`D05` 与音频卡联测 | **`未执行（需实机）`** | 需桌面交互式启动验证；可在 macOS 侧执行以下命令零配置污染试玩：<br>`MIDISPLAY_UI_NEW=1 MIDISPLAY_UI_THEME_ID=liquid-glass ./build/MiDisplay.app/Contents/MacOS/MiDisplay`<br>`MIDISPLAY_UI_NEW=1 MIDISPLAY_UI_THEME_ID=hybrid-neumorphism MIDISPLAY_UI_APPEARANCE=dark ./build/MiDisplay.app/Contents/MacOS/MiDisplay`<br>`MIDISPLAY_LEGACY_UI=1 ./build/MiDisplay.app/Contents/MacOS/MiDisplay` |
| 跨模块依赖重测 | `T08` / `N06`（普通屏跨机中继拉回完整联测）、`A01`（音频路由卡完整迁移后与 `D05` 联动复核） | **`待 M3 / M6 合入后重测`** | 按 `IMPLEMENTATION_PLAN.md` §4，M3（设备/协同）与 M6（音频）迁移时闭环复测，本阶段不提前勾销 |
