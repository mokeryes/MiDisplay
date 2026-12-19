# macOS · 文件级执行顺序

从仓库根目录工作。下列新增文件均已包含在 P1 初始提交，先审查现有代码。

| 文件 | 任务 | 检查或修改范围 |
| --- | --- | --- |
| macos/Sources/Core/UITransition.swift | 01、02、04–07 | 保持 Foundation 值模型，检验 Policy、Store、Router、Presenters 和 Preferences。测试能脱离 AppKit 运行 |
| macos/Sources/App/UITransitionAdapter.swift | 02、03、09 | 在主线程读取原状态。检查弱引用、节流后的重读、控制器替换、启动记录读取和唯一交接 |
| macos/Sources/App/MenuBarController.swift | 06、09 | 限于启动策略和右键菜单的刷新、多机协同设置。关闭面板后只走一条路径 |
| macos/Tests/UITransitionTests.swift | 10 | 扩展 runUITransitionTests，复用 tests/ui-transition 下的样例，隔离 UserDefaults suite 并清理 |

## 核对数据流

1. 只读对照 AppState.swift、MonitorController.swift 和 ExternalDisplayController.swift。智能屏取控制器 UUID，外屏取 displayKey，内置取 displayUUID。activePanelSelection 中的临时 ID 仅用于匹配当前控制器。
2. 核对 backlight、brightness 与 builtinBrightnessByDisplayId 的缺省、范围和在线条件。对比 peerLink.isConnected、clipboardSync.transfers.count 和 audioMixer.outputs.count。若上游未发布变化，记录缺口，先在适配层验证订阅方案。
3. 观察 AppState.objectWillChange 和嵌套发布者，在属性实际更新后读取。移除再添加同名控制器，检查原观察已释放，新控制器只有一份观察。不能为面板开关重复初始化 AppState。
4. 在 send、refreshAll、openSettings(pane:) 设断点。刷新一次、协同定位一次，普通设置仍使用原有上次分区。确认默认和救援模式不构造适配器。
5. 在 Mac 执行 [构建与实机清单](TESTS.md)。若 SDK 编译、可用性检查或生命周期存在问题，保留原日志及修复前后结果。不得为通过编译提高最低系统版本或改为 Xcode 工程。

回退时退出当前实例，使用强制旧入口重新启动同一构建。确认托盘和设置仍可打开，主题记录字节和业务偏好未因启动而改写。
