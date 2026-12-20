# P4b 阶段测试与实测边界报告（M3 `N01–N08` + M4 `K01–K08` + M5 `C01–C04`/`F01–F08`）

- **被测代码提交**：`bd4a8f7`（`mission/93e6-ui-p4b-link-kvm-transfer`，基线 `794fc26`）
- **测试环境**：macOS `arm64` 本地主机（Xcode Toolchain / `swiftc` / `clang++ -std=c++20`）
- **诚实原则**：本文档仅对**本机真实执行且通过**的项目标注通过；凡需 Windows 实机 MSVC/WinUI 3 SDK、双机真机跨屏 KVM/拖放/防火墙/高权限输入服务或交互式 GUI 视觉手测的项目一律诚实标注 **`未执行（需实机）`**。

---

## 1. 已在本机实跑通过的自动化门禁

### 1.1 macOS 原生测试、通用构建与稳定签名（全部通过）

| 门禁项 | 执行命令 | 实测结果 | 关键证据 |
| --- | --- | --- | --- |
| 全量 Core & P4b 单元测试 | `./test.sh` | **通过**（退出码 0） | `UIP4LinkKvmTransfer Swift tests passed`、`UIP4DisplayLayout Swift tests passed`、`UIP3Shell Swift tests passed`、`UITheme Swift tests passed`、`UITransition Swift tests passed`、`LocalSeamWarpAndDiagTests: 84 passed`、`ZeroTccCalibrationWorkspace: 6 passed` 及全部 DDC/BLE/Audio/Topology/DisplayPower/BundledAdb 套件全绿 |
| 通用架构完整构建 | `./build.sh` | **通过**（退出码 0） | 产出 `build/MiDisplay.app`（版本 `2.8.0`，零编译告警），内置 `libmidisplay_aec3_arm64.a` + `libmidisplay_aec3_x86_64.a` 与 `themes/*/theme.json` |
| 通用架构核验 | `lipo -info build/MiDisplay.app/Contents/MacOS/MiDisplay` | **通过** | `Architectures in the fat file ... are: x86_64 arm64` |
| 严格签名校验 | `codesign --verify --deep --strict build/MiDisplay.app` | **通过**（退出码 0） | 分层签名通过 |
| 稳定 DR 无 `cdhash` | `codesign -dr - build/MiDisplay.app` | **通过** | `designated => identifier "com.midisplay.app" and anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.1] /* exists */ and certificate leaf[subject.OU] = R743M6RVJ8`（**不含 `cdhash`**） |

### 1.2 Windows 纯 C++20 跨平台单测与静态红线门禁（在 macOS 上以 `clang++ -std=c++20 -Wall -Wextra -Werror` 实跑通过）

> 说明：以下 `clang++` 验证覆盖全部纯 C++20 状态机、D14 多节点与 `activeAgentSession` 插槽、`PeerUnpair` 语义提示、800ms 3×Esc 防误触、`TransferActionGuard` 跨主机/槽位复用防串台、`TransferCapsuleHud` 布局门控与主题引擎，但**绝不替代** Windows 实机 MSVC + WinUI 3 全量编译。

| 门禁项 | 编译/检查命令 | 实测结果 | 关键证据 |
| --- | --- | --- | --- |
| P4b M3/M4/M5 状态机、防串台与胶囊布局 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP4LinkKvmTransferTests.cpp` | **通过** | `UIP4LinkKvmTransfer C++20 tests passed (283 checks)` |
| P4a M1/M2 状态机与批次 63 回归 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP4DisplayLayoutTests.cpp` | **通过** | `UIP4DisplayLayout C++20 tests passed (323 checks)` |
| P3 壳与 Batch 3/4/5 门控回归 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP3ShellTests.cpp` | **通过** | `UIP3Shell C++20 tests passed (446 checks)` |
| P2 主题引擎回归 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIThemeTests.cpp` | **通过** | `UITheme Windows C++20 engine tests passed (3391 assertions)` |
| 浮层跨平台头文件/非 Win32 语法校验 | `clang++ -std=c++20 -Wall -Wextra -Werror -fsyntax-only -I windows windows/TransferCapsuleHud.cpp windows/CursorPortalOverlay.cpp` | **通过** | 零警告、零错误 |
| `.vcxproj` XML 与红线审计 | `xmllint --noout windows/MonitorSwitch.vcxproj` + 静态 grep + `git diff --check` | **通过** | XML 校验通过、`core-rs/`/`MiDisplayInputService.vcxproj`/`TrayProtocol.h` 0 改动、`TrayHost.cpp` 0 违规头/外部进程、WinUI 0 裸 `[this]`、0 `#0071E3`/`#007AFF` |

---

## 2. 未执行项目清单（`未执行（需实机）`）

以下项目需要 Windows 实机 MSVC/WinUI 3 SDK、双机局域网真机环境或桌面交互式视觉手测，**未在本批次执行**，须在后续 Windows CI 或真机验收补跑：

| 类别 | 项目 / 场景 | 当前状态 | 阻塞原因与实机验证命令 / 步骤 |
| --- | --- | --- | --- |
| Windows 编译门禁 | `MonitorSwitch.vcxproj`（含 `UIP4PeerPage.cpp`、`UIP4KvmPage.cpp`、`UIP4ClipFilesPage.cpp`、`App.cpp`、`AppState.cpp`、`TrayHost.cpp`、`UIP3QuickPanel.cpp`、`UIP3ContextMenu.cpp`、`UIP3ControlCenterWindow.cpp`、`TransferCapsuleHud.cpp`、`CursorPortalOverlay.cpp`） | **`未执行（需实机）`** | macOS 无 MSVC / WinUI 3 SDK；需在 Windows VS 2022 / `windows-2022` 运行 `.\windows\build.ps1`（`Release \| x64`） |
| Windows Win32 单测 | `UITransitionTests.cpp`、`PeerTests.cpp`、`SoftKvmTests.cpp`、`ClipboardAndFileSyncTests.cpp`、`OffHostDisconnectTests.cpp`、`InputServiceTests`、`StartupTests` | **`未执行（需实机）`** | 依赖 `<windows.h>` / WinRT / Advapi32，需在 Windows 实机以 MSVC `/std:c++20 /EHsc /permissive- /utf-8 /W4` 编译运行 |
| Windows 托盘内存门禁 | `TrayMemory.ps1`（`< 15 MiB` 私有工作集）与新旧壳切换跨进程握手 | **`未执行（需实机）`** | 需 Windows 实机对比 `MIDISPLAY_UI_NEW=1` 与 `MIDISPLAY_LEGACY_UI=1` 内存表现 |
| 双机真机协同与连接（`T08`/`T14`） | 局域网发现、手动 IPv4/IPv6+端口直连、首次入站审批 60s 过期、Windows `PeerUnpair` 提示确认、多信任主机切换清理旧任务、共享显示器中继切回、Windows 防火墙端口一键放行 | **`未执行（需实机）`** | 需 Mac + Windows 双机局域网实联验证 |
| 双机真机对称 KVM 与安全边界（`T04`/`T06`/`TH06`） | 跨屏穿越、锁定当前屏、快捷键录制（含 `Base-08` 录制期间 800ms 三连独立 `Esc` 紧急收回穿透、长按 `Esc` 不误触、单次 `Esc` 取消录制不关窗）、Windows `MiDisplayInputService` 安装/更新/UIPI 提权输入、macOS 设备控制和数据访问权限撤销立即释放、边缘辉光与拖拽徽标 | **`未执行（需实机）`** | 需真机键盘底层事件、UAC 高权限服务与跨机光标联测 |
| 双机真机剪贴板与并行文件传输（`T09`/`T10`/`T14`/`TH07`） | 单开关联动、文字/图片同步、待粘贴索引拉取与清除不伤在途任务、跨机双向拖放与回退默认目录、多任务并行暂停/继续/取消、100% 校验落盘后开放定位、关闭胶囊不停后台、主机切换防串台、双主题（`liquid-glass` / `hybrid-neumorphism` 亮暗高对比）与 `MIDISPLAY_LEGACY_UI=1` / `MIDISPLAY_UI_BATCHES=7` 回退手测 | **`未执行（需实机）`** | 需双机真机传输大文件并检验界面交互；macOS 本机可先用以下命令零配置污染试玩：<br>`MIDISPLAY_UI_NEW=1 MIDISPLAY_UI_THEME_ID=liquid-glass ./build/MiDisplay.app/Contents/MacOS/MiDisplay`<br>`MIDISPLAY_UI_NEW=1 MIDISPLAY_UI_THEME_ID=hybrid-neumorphism MIDISPLAY_UI_APPEARANCE=dark ./build/MiDisplay.app/Contents/MacOS/MiDisplay`<br>`MIDISPLAY_UI_NEW=1 MIDISPLAY_UI_BATCHES=7 ./build/MiDisplay.app/Contents/MacOS/MiDisplay`<br>`MIDISPLAY_LEGACY_UI=1 ./build/MiDisplay.app/Contents/MacOS/MiDisplay` |
