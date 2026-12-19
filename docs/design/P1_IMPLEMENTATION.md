# 第十二阶段 · P1 原生 UI 接入记录

[实施计划](IMPLEMENTATION_PLAN.md) · dev 48eb52a 基线 · 初始实现的历史验证记录，双端冷启动待验

> 本文记录 codex/ui-p1 的初始代码，所列新增源文件与样例仅在该分支可用。接手时先读 [Agent 交接入口](implementation/AGENT_HANDOFF.md)，按代码提交重新验证。

## 已接入的路径

| 范围 | macOS | Windows |
| --- | --- | --- |
| 只读适配 | UITransitionAdapter（`macos/Sources/App/UITransitionAdapter.swift`） 在主线程观察现有 AppState 和显示器控制器，控制器移除时释放订阅 | App（`windows/App.cpp`） 在现有 UI 线程接收状态后投影 TrayProtocol 快照，托盘仍独占业务服务 |
| 命令试点 | 菜单上的刷新、多机协同设置 | 刷新、面板音频设置、首次待确认信任请求定位 |
| 分派与路由 | Swift 契约（`macos/Sources/Core/UITransition.swift`） | C++ 契约（`windows/UITransition.h`） |
| 主题成功记录 | UserDefaults 中独立的 JSON Data | 宿主（`windows/TrayHost.cpp`） 读取 HKCU 独立 REG_SZ（`windows/UIThemeRecord.h`），路径为 `Software\Wuhan\MiDisplay` |

- 双端只提取屏幕身份、名称、在线状态、可用亮度和选中项，以及协同连接、传输数、音频输出数。Windows 的普通屏读数和软关屏标志只属于选中屏。没有稳定身份或身份重复时拒绝定向动作。其余详情随模块迁移。
- 按会话和递增序号接收，内容相同不重复通知。同一订阅键只保留一个回调。发出的请求最多消费一次，分派成功只表示已交给接收器。Windows 序号来自 UI 交付顺序，不能识别旧协议在宿主内已发生的设备回报乱序。
- 15 个路由（`tests/ui-transition/routes.tsv`） 携带对象和锚点，支持前进、后退。屏幕消失时丢弃失效定位，回到所在分区。旧窗口只定位到显示器、协同、音频、通用四个分区。未注册新页面时直接选旧入口，已交接后失败不重复调用。现有通用设置入口保留上次分区。
- 无新增窗口、服务或硬件写入。亮度只测试目标、版本和范围检查，真实写入仍走原控制器。原有主题和业务配置保持原路径。P1 启用时只读取 `MiDisplay.UI.ThemeRecord`，缺失、损坏或未知版本不修复、不覆盖。确认写入接口仅在隔离测试中调用，P5 再接入主题提交。

## 启动与回退

每轮先从托盘正常退出旧实例。开关只在进程启动时读取。以下示例从仓库根目录运行，Windows 建议使用单独的 PowerShell 会话。

```sh
MIDISPLAY_UI_P1=1 ./build/MiDisplay.app/Contents/MacOS/MiDisplay
# 下一轮强制旧入口
MIDISPLAY_UI_P1=1 MIDISPLAY_LEGACY_UI=1 ./build/MiDisplay.app/Contents/MacOS/MiDisplay
```

```powershell
$env:MIDISPLAY_UI_P1 = '1'
.\windows\build\P1\MiDisplay.exe
# 退出应用后再执行下一轮
$env:MIDISPLAY_LEGACY_UI = '1'
.\windows\build\P1\MiDisplay.exe
```

默认不开启 P1。强制旧入口时不创建适配层或读取主题记录。关闭测试终端即可丢弃临时变量。`MIDISPLAY_UI_BATCHES` 为十进制 0–255，位 0–7 对应 M0–M7，缺失或非法按 0。启用位和已注册处理器都必须覆盖路由表第三列的依赖掩码。`MIDISPLAY_UI_THEME=1` 仅声明候选能力。当前没有注册新页面或加载候选资源。

Windows 沿用 Ready 的 HWND 和 PID 校验。新 UI 可在 LPARAM 提交 Hello，托盘同意后返回版本标记、批次和候选位。旧请求或未启用时返回 1，旧回复或未知能力走旧路径。0 仍表示握手失败。未更改快照布局和命令编号。

## 复测与边界

在仓库根目录的 VS 2022 x64 Native Tools 命令行运行，不定义 NDEBUG。

```bat
if not exist windows\build\P1 mkdir windows\build\P1
cl /nologo /std:c++20 /EHsc /permissive- /utf-8 /W4 /Fo:windows\build\P1\UITransitionTests.obj /Fe:windows\build\P1\UITransitionTests.exe windows\tests\UITransitionTests.cpp
windows\build\P1\UITransitionTests.exe
msbuild windows\MonitorSwitch.vcxproj /m:3 /p:Configuration=Release /p:Platform=x64 /p:OutDir=%CD%\windows\build\P1\
```

- Windows 独立测试与 Release x64 构建通过。使用单独输出目录保留原 P0 程序。
- Swift 6.0.3 在 WSL 中以 Swift 5 模式运行纯 Foundation 测试通过。App 层仅完成语法解析。macOS 上仍需运行 `./test.sh` 与 `./build.sh`，验证 Combine、AppKit 和双架构编译。
- Swift 测试（`macos/Tests/UITransitionTests.swift`） 与 Windows 测试（`windows/tests/UITransitionTests.cpp`） 共用路由表和 主题记录（`tests/ui-transition/record.json`）。覆盖每页 256 种安装掩码、强制旧入口、交接失败、同名换屏、失效历史、迟到与重复消息、软关屏、重复订阅及旧配置保护。Windows 另测协商与快照投影。
- 双端实机待验。分别以默认、启用、强制旧入口冷启动，给服务初始化与原刷新入口设断点，确认每次启动只初始化一套服务，连续开关面板后单击刷新只交接一次。检查协同与音频入口、旧配置和正常退出。Windows 另测旧宿主与新 UI、新宿主与旧 UI，记录启动和消息往返耗时供后续超时设计使用。未完成前不关闭 P1 实机验收。
