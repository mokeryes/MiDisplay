# P5 阶段测试与实测边界报告（双主题在线切换与 `TH01–TH12` 验证）

- **被测代码提交**：`3faf827`（`mission/cf53-ui-p5-dual-theme-live`，基线 `e807ae5`）
- **测试环境**：macOS `arm64` 本地主机（Xcode Toolchain / `swiftc` / `clang++ -std=c++20`）
- **诚实原则**：本文档仅对**本机真实执行且通过**的自动化门禁标注通过；凡需 Windows 实机 MSVC/WinUI 3 SDK、`TrayMemory.ps1` 实机采样、或双端真机 GUI/VoiceOver/Narrator/热插拔/外接屏手测的项目，一律诚实标注 **`未执行（需实机）`**。

---

## 1. 已在本机实跑通过的自动化门禁（`@ 3faf827`）

### 1.1 macOS 原生测试、通用构建与稳定签名（全部通过）

| 门禁项 | 执行命令 | 实测结果 | 关键证据 |
| --- | --- | --- | --- |
| 全量 Core & P5 `TH01–TH12` 单元测试 | `./test.sh` | **通过**（退出码 0） | `UIP5DualThemeLive Swift tests passed (TH01-TH12)`、`UIP3Shell Swift tests passed`、`UIP4DisplayLayout Swift tests passed`、`UIP4LinkKvmTransfer Swift tests passed`、`UIP4AudioSettings Swift tests passed (212 assertions)`、`UITheme Swift tests passed`、`UITransition Swift tests passed`、`AudioMixerStateAndGainTests`（21/21）、`AudioHalLifecycleAndLoggingTests`（20/20）、`AudioMediaWireAndDspTests`（9/9）、`LocalSeamWarpAndDiagTests`（84/84）、`BundledAdb`（4/4）、`ZeroTccCalibrationWorkspace`（6/6）及 `main.swift` 全部 21 套件全绿 |
| 通用架构完整构建 | `./build.sh` | **通过**（退出码 0） | 产出 `build/MiDisplay.app`（版本 `2.8.0`，零编译告警），内置 `libmidisplay_aec3_arm64.a` + `libmidisplay_aec3_x86_64.a` 与双主题资源 `Resources/themes/liquid-glass/theme.json`、`Resources/themes/hybrid-neumorphism/theme.json` |
| 通用架构核验 | `lipo -info build/MiDisplay.app/Contents/MacOS/MiDisplay` | **通过** | `Architectures in the fat file: build/MiDisplay.app/Contents/MacOS/MiDisplay are: x86_64 arm64` |
| 严格签名校验 | `codesign --verify --deep --strict build/MiDisplay.app` | **通过**（退出码 0） | 分层签名（`adb` + 主包）验证通过 |
| 稳定 DR 无 `cdhash` | `codesign -dr - build/MiDisplay.app` | **通过** | `designated => identifier "com.midisplay.app" and anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.1] /* exists */ and certificate leaf[subject.OU] = R743M6RVJ8`（**不含 `cdhash`**） |

### 1.2 Windows 纯 C++20 跨平台单测与静态红线门禁（在 macOS 上以 `clang++ -std=c++20 -Wall -Wextra -Werror` 实跑通过）

> 说明：以下 `clang++` 验证覆盖全部纯 C++20 跨进程主题事务状态机（`HostThemeCoordinator`）、零 WinRT `ThemeRecordCodec` / `PendingVerifyCodec`、`TrayProtocol` 版本化 POD 载荷、`Shell-07` 模型与 `TH01–TH12` 契约，但**绝不替代** Windows 实机 MSVC + WinUI 3 全量编译与 `TrayMemory.ps1` 运行。

| 门禁项 | 编译/检查命令 | 实测结果 | 关键证据 |
| --- | --- | --- | --- |
| P5 双主题在线切换与 `TH01–TH12` | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP5DualThemeLiveTests.cpp` | **通过** | `UIP5DualThemeLive Windows C++20 tests passed (1342 checks)` |
| P3 壳与 `Shell-07` 解锁回归 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP3ShellTests.cpp` | **通过** | `UIP3Shell C++20 tests passed (492 checks)` |
| P2 主题引擎与共享夹具回归 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIThemeTests.cpp` | **通过** | `UITheme Windows C++20 engine tests passed (3391 assertions)` |
| P4a M1/M2 状态机回归 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP4DisplayLayoutTests.cpp` | **通过** | `UIP4DisplayLayout C++20 tests passed (330 checks)` |
| P4b M3/M4/M5 状态机回归 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP4LinkKvmTransferTests.cpp` | **通过** | `UIP4LinkKvmTransfer C++20 tests passed (290 checks)` |
| P4c M6/M7 状态机回归 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP4AudioSettingsTests.cpp` | **通过** | `UIP4AudioSettings tests passed (411 checks)` |
| 工程与红线静态门禁 | `xmllint --noout windows/MonitorSwitch.vcxproj` + 静态扫描 + `git diff --check` | **通过** | `.vcxproj` XML 通过；`TrayHost.cpp` 0 违规头文件与 0 `RoInitialize`；`core-rs/` 与版本号文件 0 改动；45 个变更文件 0 Emoji、0 违规 `#0071E3`/`#007AFF` 蓝 |

---

## 2. `TH01–TH12` 自动化覆盖与真机边界矩阵

| 编号 | 场景 | macOS 自动化（`UIP5DualThemeLiveTests.swift`） | Windows C++20 自动化（`UIP5DualThemeLiveTests.cpp`） | 真机 / 视觉手测状态 |
| --- | --- | --- | --- | --- |
| `TH01` | 新装/无记录升级默认 `liquid-glass + system`，旧偏好不变、启动零写盘 | **通过** | **通过** | Mac 实机待手测验证 |
| `TH02` | `quiet-ink` 与双内置主题浅/深/减少动态效果变量一致 | **通过** | **通过** | Mac 实机视觉待手测 |
| `TH03` | 63 组件唯一归属 13 样式组，非法部位/类型/状态提交前拒绝 | **通过** | **通过** | 已由确定性引擎测试闭环 |
| `TH04` | 重复键/未来 `schemaVersion`/畸形色/禁蓝/路径穿越整包拒收 vs 损坏预览 PNG 局部回退 | **通过** | **通过** | 已由确定性引擎测试闭环 |
| `TH05` | 连续快切最新胜出、迟到旧响应丢弃、隔离预览零落盘、OS 明暗翻转不改配置 | **通过** | **通过** | Mac 实机待手测 |
| `TH06` | 滑杆/调音块/旋钮/画布拖拽、快捷键录制、风险确认、实屏校准安全点推迟与取消 | **通过**（含切页/关窗清理回归） | **通过**（含宿主校准暂停超时） | 双端实机交互待手测 |
| `TH07` | 跨机拖放、并行传输、混音与收音期间换肤零业务写入命令 | **通过** | **通过** | 双机实联待手测 |
| `TH08` | macOS 13 回退 vs macOS 26+ 原生玻璃；Win 高对比度/降透明/浮层令牌与识别卡重绘 | **通过**（含 `#available` 通用编过） | **通过**（含 `ComputeOverlayColors` 浅深断言） | 双端多系统/高对比度/混合 DPI 待实机手测 |
| `TH09` | Windows 双进程准备失败、准备/提交超时、安全点不计入超时、UI 断连回滚与重连先 `Sync` | 不适用（单进程） | **通过**（`HostThemeCoordinator` 全流程仿真） | Windows 实机双进程待手测 |
| `TH10` | 写失败回滚 `"主题设置未保存"`、未来 `recordVersion: 2`/损坏记录零覆写、首次绘制崩溃跳过、启动回退后恢复默认修复 | **通过**（含回退后 `canRestoreDefault == true`） | **通过**（含 `activeMatchesPersisted_` 恢复落盘） | 双端真机异常恢复待手测 |
| `TH11` | 3 轮 × 10 次连续切换与预览开闭压测、观察者/计时器零累积 | **通过** | **通过** | Windows 实机 `TrayMemory.ps1`（`< 15 MiB`）待补跑 |
| `TH12` | 键盘焦点、`Esc` 优先级、单次确认播报（取消/失败不误播）、`MIDISPLAY_LEGACY_UI=1` 救援 | **通过** | **通过** | VoiceOver / Narrator 真机读屏待手测 |

---

## 3. 未执行项目清单（`未执行（需实机）`）

| 类别 | 项目 / 场景 | 当前状态 | 实机验证命令 / 步骤 |
| --- | --- | --- | --- |
| Windows 编译与打包门禁 | `MonitorSwitch.vcxproj`（`Release \| x64`，含 `UIThemeTransaction.h`、`TrayHost.cpp`、`App.cpp`、`UIP3ControlCenterWindow.cpp`、`VolumeHud.cpp` 等）及 `package.ps1` | **`未执行（需实机）`** | Windows VS 2022 运行 `.\windows\build.ps1 -Configuration Release -Platform x64` 与 `.\windows\package.ps1` |
| Windows Win32 单测 | `UITransitionTests.cpp`、`StartupTests`、`VolumeTests`、`InputServiceTests` 等依赖 Win32/WinRT 套件 | **`未执行（需实机）`** | Windows 实机 MSVC `/std:c++20 /EHsc /permissive- /utf-8 /W4` 编译运行 |
| Windows 托盘内存门禁 | `TrayMemory.ps1` 验证 `MIDISPLAY_UI_NEW=1` 与双主题反复切换后托盘私有工作集 **`< 15 MiB`** 且零加载 `Microsoft.UI.Xaml.dll` / `Microsoft.WindowsAppRuntime.dll` / `d3d11.dll` | **`未执行（需实机）`** | `pwsh ./windows/tests/TrayMemory.ps1 -Executable ./windows/build/Release/MiDisplay.exe` |
| macOS 真机完整新版与双主题手测 | 在真实 Mac 桌面逐项体验完整 15 页控制中心、快捷面板、右键菜单、全部浮层、**`Shell-07` Liquid Glass ↔ Hybrid Neumorphism 在线一键热切、隔离预览、外观跟随/浅/深、拖拽期间切主题安全点推迟、VoiceOver 读屏、以及重启后偏好持久化与 `MIDISPLAY_LEGACY_UI=1` 救援回退** | **`待用户实机验收`** | 完整新版双主题体验：<br>`MIDISPLAY_UI_NEW=1 ./build/MiDisplay.app/Contents/MacOS/MiDisplay`<br>旧入口救援回退：<br>`MIDISPLAY_LEGACY_UI=1 ./build/MiDisplay.app/Contents/MacOS/MiDisplay` |
