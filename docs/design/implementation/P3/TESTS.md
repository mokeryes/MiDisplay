# P3 验收清单

本轮实测环境：**macOS 27.2.1（Apple Silicon `arm64`）**，被测代码提交：**`1f1ba3a`**（基线 `feat/ui-refactor` = `002a69d`）。严格遵循诚实口径：仅勾选**已真实执行并通过**的条目；受当前无 Windows 实机/SDK 或桌面真机 GUI 交互限制的条目一律保持未勾选并明确标为 **`未执行（需实机）`**。

## 实测分层汇总

| 层级 | 范围 | 结果与关键证据 |
| --- | --- | --- |
| 1. macOS 本机已执行且通过 | `./test.sh` 全量单测、通用架构 `./build.sh`（`arm64 + x86_64`）、分层稳定签名校验、红线静态扫描 | `./test.sh` 退出码 `0`（含 `UIP3Shell Swift tests passed`、`UITheme Swift tests passed`、`UITransition Swift tests passed`、`LocalSeamWarpAndDiagTests: 84 passed`、`AudioMixerStateAndGainTests: 21 passed`、`BundledAdb: 4 passed`、`ZeroTccCalibrationWorkspace: 6 passed` 等全部套件）；`./build.sh` 版本 `2.8.0` 退出码 `0`，`lipo`: `x86_64 arm64`，`codesign --verify --deep --strict build/MiDisplay.app` 通过，DR 锚定 `subject.OU = R743M6RVJ8` 且**不含 `cdhash`**，`Contents/Resources/themes/` 仅含 `hybrid-neumorphism/theme.json` 与 `liquid-glass/theme.json` |
| 2. Windows 纯头文件 C++20 Mac 侧交叉核验（不替代 Windows MSVC/WinUI 3 实机） | `windows/TrayProtocol.h`、`windows/UITransition.h`、`windows/UIThemeEngine.h`、`windows/UIP3ShellModel.h`、`windows/tests/UIThemeTests.cpp`、`windows/tests/UIP3ShellTests.cpp`、`MonitorSwitch.vcxproj` XML 与静态红线检查 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIThemeTests.cpp` 零警告通过 **3,391 assertions**；`clang++ -std=c++20 -Wall -Wextra -Werror -I windows windows/tests/UIP3ShellTests.cpp` 零警告通过 **404 checks**（覆盖 N1 82/105/127/158/180+ 字符路径与 FNV-1a 无碰撞规范化、N3 默认 `backlight=0`/三态/非内置下限 `1`/内置 `0..100`、P0-1 目标身份 `WM_COPYDATA` POD 契约、Shell-01–07、15 目标路由与 D09 跳重 `CanGoBack`/`CanGoForward`、T03 热插拔同名替换锁与 Esc 优先级）；`MonitorSwitch.vcxproj` XML 解析通过，静态审计 0 裸 `[this]` / 0 禁用头文件 / 0 禁用色值与 Shell 命令 |
| 3. 未执行（需实机） | Windows VS 2022 MSVC + WinUI 3 全量编译与 `UITransitionTests.cpp` / `TrayMemory.ps1`（`< 15 MiB`）；双端真机 GUI 交互手测（`T01`/`T02`/`T03`/`T13`/`T15`、双主题实屏观感、物理外接屏热插拔） | 当前无 Windows 实机与 Windows App SDK，且为保护本机桌面正在运行的生产实例与硬件环境未实跑真机 GUI / 热插拔，全部留待实机补测 |

## 门禁与场景逐项核验

### 构建、签名与红线门禁
- [x] **P3-B01（macOS 全量单测、通用架构构建与稳定签名）**：提交 `1f1ba3a` 实测全部通过：
  - `./test.sh`：退出码 `0`（`UIP3Shell Swift tests passed`、`UITheme Swift tests passed`、`UITransition Swift tests passed` 及全部既有核心测试全绿）。
  - `./build.sh`：退出码 `0`（版本 `2.8.0`，覆盖全部新增 `UIP3*.swift` 与 `UITransitionAdapter` / `MenuBarController` / `PanelContent` / `MonitorSwitchApp`）。
  - `lipo -info build/MiDisplay.app/Contents/MacOS/MiDisplay`：`x86_64 arm64`。
  - `codesign --verify --deep --strict build/MiDisplay.app`：退出码 `0`。
  - `codesign -dr - build/MiDisplay.app`：`designated => identifier "com.midisplay.app" and anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.1] /* exists */ and certificate leaf[subject.OU] = R743M6RVJ8`（不含 `cdhash`）。
- [ ] **P3-B02（Windows 实机 MSVC / WinUI 3 编译、`UITransitionTests.cpp` 与托盘内存门禁 `< 15 MiB`）**：**未执行（需实机）**。
  - 需在 Windows VS 2022 x64 实机执行：
    ```bat
    cl /nologo /std:c++20 /EHsc /permissive- /utf-8 /W4 /I windows /Fe:windows\build\P3\UIThemeTests.exe windows\tests\UIThemeTests.cpp
    windows\build\P3\UIThemeTests.exe
    cl /nologo /std:c++20 /EHsc /permissive- /utf-8 /W4 /I windows /Fe:windows\build\P3\UIP3ShellTests.exe windows\tests\UIP3ShellTests.cpp
    windows\build\P3\UIP3ShellTests.exe
    cl /nologo /std:c++20 /EHsc /permissive- /utf-8 /W4 /I windows /Fe:windows\build\P3\UITransitionTests.exe windows\tests\UITransitionTests.cpp
    windows\build\P3\UITransitionTests.exe
    msbuild windows\MonitorSwitch.vcxproj /m:3 /p:Configuration=Release /p:Platform=x64 /p:OutDir=%CD%\windows\build\P3\
    pwsh -File windows\tests\TrayMemory.ps1
    ```

### N1、N3 与纯状态机自动化契约验证
- [x] **P3-N1（Windows `stableKey` 截断根修纯逻辑单测）**：`UIP3ShellTests.cpp` 实跑验证 82 / 105 / 127 / 158 字符真实 CCD 路径原样保留、`> 158` 字符经跨平台 64-bit FNV-1a 规范化为 141 字符无碰撞键且 `Project()` 正确投影为 `external:` / `builtin:`，同时防御性拒绝未规范化的 `159`/`160` 溢出原始缓冲。
- [x] **P3-N3（双端亮度默认值 `0` 与非内置写入下限 `1` 对齐单测）**：`UITransitionTests.swift`、`UIP3ShellTests.swift`、`UIP3ShellTests.cpp` 实跑验证：默认/未读 `backlight = 0` 投影为 `nil`/`std::nullopt`（渲染 `.unknown` 绝不伪装 `0%`）；非内置 `smart:`/`external:` 写 `0` 拒绝、写 `1..100` 放行；内置 `builtin:` 读写 `0..100` 放行；`sleeping = true` 阻断写入。
- [x] **P3-CORE（`Shell-01`–`Shell-07`、15 目标路由、热插拔锁与零重复命令纯逻辑单测）**：Swift（`UIP3ShellTests.swift`）与 C++20（`UIP3ShellTests.cpp`）双端实跑通过，覆盖 `Shell-01` 图标优先级、`Shell-02`/`Shell-03` 首开默认「屏幕」/记忆标签/连续开关零重复命令/`E06` 空态引导、`Shell-04` 右键菜单分区顺序、`Shell-05` 15 目标导航/首开概览/记忆页/显式目标优先/D09 跳重 `CanGoBack`/`CanGoForward`/D04 不二次回退、`Shell-06` 严格只读概览、`Shell-07` 只读主题骨架与不落盘预览覆盖、T03 拖中拔屏同名替换零误写与重连重载、`EscPriorityResolver` 双平台优先级 1–6、`BaseRangeState::SyncUnknown(false)` 清除拖拽状态、`SetBrightnessByTargetPayload` POD 契约。

### 实机 GUI 与桌面验收场景（`未执行（需实机）`）
- [ ] **T01（高频左/右键托盘、进详情与返回无重复窗口与状态保持）**：**未执行（需实机）**（纯状态机逻辑已由 `UIP3ShellTests` 覆盖）。
- [ ] **T02（滑块标准滚轮 2 格 / Shift+滚轮 1 格 / 页面滚动防误触）**：**未执行（需实机）**（纯控制器逻辑已在 P2/P3 单测覆盖）。
- [ ] **T03（拖动亮度中物理拔屏 + 同名替换屏占位零误写 + 恢复重载）**：**未执行（需实机）**（双端状态机锁与 Windows 目标身份 `WM_COPYDATA` 契约已由单测与 L4 审计覆盖）。
- [ ] **T13（键盘 Tab 顺序 + VoiceOver / 讲述人全链路无焦点陷阱）**：**未执行（需实机）**（代码已配置完整 Accessibility / AutomationProperties 标签与焦点顺序）。
- [ ] **T15（多 DPI / 缩放到小屏溢出 / 减少动效 / 浅深色与双主题注入切换）**：**未执行（需实机）**（支持通过 `MIDISPLAY_UI_NEW=1 MIDISPLAY_UI_THEME_ID=liquid-glass|hybrid-neumorphism MIDISPLAY_UI_APPEARANCE=light|dark` 在真机快速验证）。
- [ ] **TH01–TH04（实机升级默认主题与双端真机双主题视觉验收）**：**未执行（需实机）**（引擎与共享夹具 0 漂移已由 `UIThemeTests` 3,391 断言 + Swift `UIThemeTests` 验证）。

### macOS 真机手测参考命令（保留默认旧入口，不污染持久偏好）
```sh
# 1) 默认旧入口回归（零新壳逻辑）
open build/MiDisplay.app

# 2) 启用 P3 新壳（Liquid Glass 默认）
MIDISPLAY_UI_NEW=1 build/MiDisplay.app/Contents/MacOS/MiDisplay

# 3) 启用 P3 新壳 + 混合新拟态深色只读预览注入（不写 UserDefaults）
MIDISPLAY_UI_NEW=1 MIDISPLAY_UI_THEME_ID=hybrid-neumorphism MIDISPLAY_UI_APPEARANCE=dark build/MiDisplay.app/Contents/MacOS/MiDisplay

# 4) 救援开关强制回退旧界面
MIDISPLAY_UI_NEW=1 MIDISPLAY_LEGACY_UI=1 build/MiDisplay.app/Contents/MacOS/MiDisplay
```
