# P1 验收清单

本轮实测环境：**macOS 27.2.1（Build 26B131，Apple Silicon `arm64`）**，被测代码提交：**`a9d56e3`**（合入 `ba5640d`、`c32db9b`）。仅勾选**完整运行并通过**的条目（当前仅 `B02`）；凡受当前 Mac 环境限制未完成 Windows 端或完整交互式 GUI/硬件实测的条目，**严禁勾选虚报通过**，均按以下三层状态诚实登记：

1. **macOS 本机已运行且通过**
2. **Windows 纯头文件核心逻辑 Mac 侧辅助静态/C++20 逻辑复核（绝不替代 `B01`）**
3. **受环境限制未运行、需 Windows/Mac 实机补测**

## 实测分层汇总

| 层级 | 范围 | 结果与关键证据 |
| --- | --- | --- |
| macOS 本机已运行且通过 | `B02`、Mac 侧 `C01–C08` 自动化、Mac 进程级 3 轮 env + 隔离 `UserDefaults` | `./test.sh` 全绿（含 `LocalSeamWarpAndDiagTests: 84 passed, 0 failed`、`AudioMixerStateAndGainTests: 21 passed`、`AudioMediaWireAndDspTests: 9 passed`、`BundledAdb: 4 passed`、`ZeroTccCalibrationWorkspace: 6 passed`、`UITransition Swift tests passed`）；`./build.sh` 版本 `2.8.0` 通过，`lipo` 为 `x86_64 arm64`，`codesign --verify --deep --strict` 退出码 `0`，DR 锚定 `subject.OU = R743M6RVJ8` 且**不含 `cdhash`** |
| Windows Mac 侧辅助复核（不替代 `B01`） | `windows/UITransition.h` 纯头文件语法与独立逻辑 | `clang++ -std=c++20 -Wall -Wextra -Werror -I windows` 零警告通过，并实跑独立逻辑自检（`Policy::Parse`、`Negotiate`/`Decode`、15 路由×256 掩码、Q1 死锁修复、Q2 token 快照、Q3 重复/空键投影拦截）。因 `UIThemeRecord.h` / `App.cpp` / `UITransitionTests.cpp` 依赖 WinRT/Win32 SDK，**绝不冒充 Windows `B01` MSVC 全量编译与实机测试通过** |
| 受环境限制未运行（需实机补测） | Windows `B01`、`C01–C08`、`W01–W02`、`N01–N04`（含 N5 `TrayMemory.ps1`）；Mac 交互式 GUI `N01–N04`、第二台外接屏热插拔；P0 `R01–R05` | 当前仅 Mac 环境且仅单台 `Mi Monitor` 在线；本机存在运行中生产实例 `/Applications/MiDisplay.app`（PID 67952），因 `MonitorSwitchApp` 无单实例互斥，为保护用户现场未强行双开实机 App |

## 构建

从仓库根目录执行 [初始记录中的 Windows 命令](../../P1_IMPLEMENTATION.md)。在 VS 2022 x64 Native Tools 下显式启用断言，不定义 NDEBUG。路径有空格时将整个 OutDir 参数用双引号括起，末尾使用正斜杠。保留 P0 对照产物。

- [ ] B01 独立 C++ 测试编译并执行，确认输出 UITransition Windows tests passed，MSBuild Release x64 成功。单独记录警告与生成文件。
  - **状态：未运行（受当前 Mac 环境限制，需 Windows 实机补测）**。须在 Windows VS 2022 x64 下以 `/std:c++20 /EHsc /permissive- /utf-8 /W4` 编译运行 `windows/tests/UITransitionTests.cpp`、`msbuild Release x64` 输出到 `windows\build\P1\`，并执行 `TrayMemory.ps1`（含 **N5** 开启 `MIDISPLAY_UI_P1=1` 时 `< 15 MiB` 私有工作集必测回归）。
  - **辅助静态复核（不替代本项）**：Mac 侧已用 `clang++ -std=c++20 -Wall -Wextra -Werror -I windows` 对纯头文件 `windows/UITransition.h` 完成零警告编译及独立逻辑自检通过；L4 审校确认 MSVC/WinRT 静态兼容。
- [x] B02 在 Mac 执行以下命令，每步检查退出码。确认 runUITransitionTests 实际运行，完整 App 编译覆盖 UITransitionAdapter。核对 macOS 13 目标、arm64 与 x86_64、稳定签名和 DR。签名不满足项目要求时停止安装及权限验证，记录阻塞。
  - **状态：通过（macOS 27.2.1 / Build 26B131 / `arm64`，被测提交 `a9d56e3`）**。
  - `./test.sh`：全部核心与扩展单测 0 失败（含 `LocalSeamWarpAndDiagTests: 84 passed, 0 failed`、`AudioMixerStateAndGainTests: 21 passed`、`AudioMediaWireAndDspTests: 9 passed`、`BundledAdb: 4 passed`、`ZeroTccCalibrationWorkspace: 6 passed`、`UITransition Swift tests passed`）。
  - `./build.sh`：构建成功（版本 `2.8.0`，覆盖 `UITransitionAdapter.swift` 零报错）。
  - `lipo -archs build/MiDisplay.app/Contents/MacOS/MiDisplay`：`x86_64 arm64`。
  - `codesign --verify --deep --strict build/MiDisplay.app`：退出码 `0`（通过）。
  - `codesign -dr - build/MiDisplay.app`：`designated => identifier "com.midisplay.app" and anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.1] /* exists */ and certificate leaf[subject.OU] = R743M6RVJ8`（`$0` 稳定签名，**不含 `cdhash`**）。

```sh
./test.sh
./build.sh
lipo -archs build/MiDisplay.app/Contents/MacOS/MiDisplay
codesign --verify --deep --strict build/MiDisplay.app
codesign -dr - build/MiDisplay.app
```

## 双端自动化

双端完整勾选需同时具备 Mac 与 Windows 实机自动化证据。当前 **Mac 侧已全部运行通过**；**Windows 侧完整 `UITransitionTests.cpp`（含注册表与 WinRT JSON）待 Windows 实机补测**，故以下条目保持未勾选，逐项注明平台状态。

- [ ] C01 无设备、内置、智能和外接屏，缺失亮度与真实 0 分开。离线、软关屏、缺失及重复身份均拒绝定向请求。
  - **Mac 侧：通过**（`UITransitionTests.swift` L116+ 随 `./test.sh` 通过）。**Windows 侧：未运行**（纯头文件 `UITransition.h` 投影/空重复键拦截经 Mac 侧 `clang++` 辅助通过，完整 `UITransitionTests.cpp` 待 MSVC 补测）。
- [ ] C02 A、B 同名，A 发出请求尚未消费时移除 A 并选 B。旧请求拒绝，B 写入数为 0。重复旧快照不能恢复 A。
  - **Mac 侧：通过**（随 `./test.sh` 通过）。**Windows 侧：未运行**（待 MSVC 补测）。
- [ ] C03 同键注册两次、相同内容重复交付、取消注册、错误会话、较小序号。首次变化只通知有效监听一次。增加回调中替换与嵌套发布，验证无过期通知。
  - **Mac 侧：通过**（`UITransitionTests.swift` L181+ 含 Q2 单调 `token` 替换验证通过）。**Windows 侧：未运行**（纯头文件 Q2 token 快照经 Mac 侧 `clang++` 辅助通过，完整 `CheckObservers()` 待 MSVC 补测）。
- [ ] C04 亮度假接收器测试 0、1、100、101、过期版本、重放、逆序消费及拒绝交接。一次成功只计一次，交接后快照不自行变化。刷新失败不重试。
  - **Mac 侧：通过**（随 `./test.sh` 通过）。**Windows 侧：未运行**（待 MSVC 补测）。
- [ ] C05 逐行核对 15 个页面旧分区和依赖。检查对象、锚点、连续重复打开、第 65 次跳转、前进后分叉、空栈和处理器失败不改历史。
  - **Mac 侧：通过**（`UITransitionTests.swift` L234+ 含 N4 `maxHistory = 64` 裁剪与独立工作目录夹具解析通过）。**Windows 侧：未运行**（纯头文件 15 路由×256 掩码经 Mac 侧 `clang++` 辅助通过，完整 `CheckNavigation()` 待 MSVC 补测）。
- [ ] C06 执行 [Q1](REVIEW.md) 的降级重合序列，双端均能继续返回概览。另测拔屏后跨分区回跳且不误选同名屏。
  - **Mac 侧：通过**（`UITransitionTests.swift` L234+ 通过）。**Windows 侧：未运行**（纯头文件 Q1 死锁修复经 Mac 侧 `clang++` 辅助通过，完整 Q1 Scenario 1–5 待 MSVC 补测）。
- [ ] C07 枚举 0–255 注册掩码，再变化启用掩码。缺依赖只调旧入口，依赖齐全只调新入口，处理器拒绝也不再回退。检查默认、救援优先、非法开关。
  - **Mac 侧：通过**（随 `./test.sh` 通过；另经独立 Swift 子进程 3 轮真实环境变量实跑验证默认/启用/救援优先）。**Windows 侧：未运行**（纯头文件 `Policy::Parse` 与 15 路由×256 掩码经 Mac 侧 `clang++` 辅助通过，完整测试待 MSVC 补测）。
- [ ] C08 临时偏好域与唯一测试注册表根分别覆盖不存在、有效、缺 previous、非法 appearance、损坏、超长、未来版本。保存拒绝后原值及旧键不变，清理仅限本次新建的测试域。
  - **Mac 侧：通过**（`UITransitionTests.swift` L401+ 覆盖 `"previous": null`、省略 `previous`、非法字段类型、非法 `appearance`、4096/4097 字节边界、非 `Data` 值与未来版本/损坏 JSON 零覆写；另经隔离 `UserDefaults` 子进程验证零写入且损坏值原样保留，确认本机真实 `com.midisplay.app` 未产生 `MiDisplay.UI.ThemeRecord` 键）。**Windows 侧：未运行**（`UIThemeRecord.h` 与注册表 `REG_DWORD`/`REG_SZ` 4096/4097 UTF-16 码元矩阵依赖 WinRT/Win32 SDK，待 Windows 实机补测）。

## Windows 专项

- [ ] W01 新宿主和新 UI 双方启用时解出批次与候选位。任一旧端或停用时握手成功仍走旧路径。未知非零回复禁用适配，零回复保留原失败行为。异常数量、越界选中、截断键不得越界或误定向。
  - **状态：未运行（待 Windows 实机补测）**。纯头文件 `Negotiate` / `Decode` 经 Mac 侧 `clang++` 辅助自检通过，绝不替代 Windows 完整测试与 `W02` 跨进程验证。
- [ ] W02 记录新新、新旧、旧新、旧旧的宿主和 UI 构建标识与实际握手结果。重连后首次状态可见，旧端点被拒，宿主服务初始化次数不增加。纯函数协商用例不能代替跨进程验证。
  - **状态：未运行（待 Windows 实机补测）**。须实跑 4 组合跨进程握手与崩溃重连。

## 双端实机

使用 [启动示例](../../P1_IMPLEMENTATION.md)。每轮关闭前一个实例，清除上一轮环境变量。记录托盘和 UI 各自的 PID、初始化次数、入口调用次数及启动时间。计时从启动至可打开面板，另记 Windows Ready 往返时间，暂不制定超时阈值。

- [ ] N01 默认无开关、P1=1、P1=1 且 LEGACY_UI=1 三轮冷启动，变量均使用 MIDISPLAY_ 前缀，P1 的完整变量名为 MIDISPLAY_UI_P1。每轮只有一套业务服务，只有第二轮创建适配器。三轮可打开旧窗口、刷新和正常退出。
  - **Mac 进程级环境变量子进程实测（部分实测，仅契约/子进程层）**：默认无 env → `enabled=false`；`MIDISPLAY_UI_P1=1 MIDISPLAY_UI_BATCHES=3 MIDISPLAY_UI_THEME=1` → `enabled=true batches=3 candidate=true`；`MIDISPLAY_UI_P1=1 MIDISPLAY_LEGACY_UI=1` → `enabled=false`。
  - **完整应用冷启 GUI：未运行**。Mac 本机已有生产实例 `/Applications/MiDisplay.app`（PID 67952）运行且 `MonitorSwitchApp` 无单实例互斥，为保护用户现场未强行双开实机 App，需退出原应用或独立测试账户下实测。**Windows 端：未运行**。
- [ ] N02 连续开关面板十次，再单击刷新一次。原入口只调用一次。单独观察后台刷新，记录与本次用户操作的关联。热拔插后旧观察释放，新观察只接收一次。
  - **Mac 端：未运行（环境限制）**。完整 GUI 同 `N01` 保护现场未双开；此外本机当前仅检测到单台 `Mi Monitor` 在线，无第二台外接屏可执行物理热插拔。**Windows 端：未运行**。
- [ ] N03 Mac 协同设置、Windows 音频设置与受控信任请求分别定位原分区，普通设置记忆上次分区。只观察信任提示，无自动接受或拒绝。
  - **状态：未运行（双端实机待补测）**。原因同 `N01`。
- [ ] N04 在隔离配置中比较启用前、启用后、强制旧入口后的主题记录和业务偏好。区分原有窗口正常记忆与异常写入。无主题记录时启动不新增键，损坏时保留原始值。
  - **Mac 隔离 `UserDefaults` 子进程验证（部分实测）**：确认零写入与损坏值原样保留，且本机真实 `com.midisplay.app` 未产生 `MiDisplay.UI.ThemeRecord` 键。**完整应用冷启 GUI 与 Windows 端：未运行**（原因同 `N01`）。

## 独立基线与后续跟踪

- **P0 独立基线（`R01–R05`）**：未在 P1 内替代，仍独立在 [实机基线](../../P0_BASELINE.md) 跟踪。
- **Windows N5 内存回归**：随 `B01` 一并在 Windows 实机跑 `TrayMemory.ps1`（`MIDISPLAY_UI_P1=1` 下私有工作集 `< 15 MiB`）。
