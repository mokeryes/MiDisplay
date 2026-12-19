# Windows · 文件级执行顺序

| 文件 | 任务 | 允许范围 |
| --- | --- | --- |
| windows/UITransition.h | 01–06、08 | Project、Store、Presenters、Policy、Negotiate、Decode。保持现有消息与结构布局 |
| windows/UIThemeRecord.h | 07 | 独立 REG_SZ 的读取、版本与限长防护，仅隔离测试调用确认写入 |
| windows/TrayHost.cpp | 06–08 | 启动选择、记录读取和 Ready 回复。保留 PID、当前子进程、退出状态和端点校验 |
| windows/App.h、windows/App.cpp | 03、04、08、09 | OnLaunched、状态交付、PostCommand、DispatchUI、Show，核对 UI 线程与端点生命周期 |
| windows/SettingsWindow.h | 05、09 | 只允许复用 SwitchPane 与 Show 的旧分区定位入口 |
| windows/MonitorSwitch.vcxproj | 10 | 核实头文件已纳入，保持原构建目标、依赖与发布配置 |
| windows/tests/UITransitionTests.cpp | 10 | 独立编译测试，覆盖头文件自包含、快照边界、协商和隔离注册表 |

## 接线审查

1. 以 TrayProtocol.h 为只读依据。限制 monitorCount、physicalDisplayCount、传输和输出计数。只在有界数组中找字符串终止符。智能屏按 id、通用屏按 stableKey、内置按物理槽稳定键。选中索引非法时不得借用其他屏的亮度。
2. 托盘先读环境再创建入口。读取主题时核对 WinRT 初始化与释放配对，不能影响宿主已有线程模型。HKCU 下 Software\Wuhan\MiDisplay 的正式记录只读，测试使用唯一临时根。
3. 新 UI 请求 Ready，沿用原身份验证。协商通过后创建 Store，接收首次快照，核对会话标识与消息目标一致。旧回复直接走原路径。重启 UI 后旧端点不能再下发操作。
4. PostCommand 仅拦截已启用的 Refresh，最多投递一次。面板音频和首次信任提示分别定位 Audio、Synergy。明确目标可定位 Monitors、General。普通设置仍无强制分区。不得更改同意、拒绝或配对状态。
5. 按 [W01–02](TESTS.md) 测试旧新组合。若无法让真实不同版本配对，单独报告模拟覆盖与实机阻塞，禁止为方便测试绕过宿主身份校验。

回退时从托盘正常退出，确认 UI 子进程随之退出。以救援环境启动宿主，确认原有 UI 能打开、刷新和退出，不单独启动 UI 子进程。
