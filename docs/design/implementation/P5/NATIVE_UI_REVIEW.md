# 原生 UI 复核记录

本轮基于 `feat/ui-refactor` 的 `58a4154` 工作树。参照 [双主题原型](../../../../prototypes/liquid-glass/)、[交互规范](../../INTERACTION.md) 和 [验收规范](../../ACCEPTANCE.md)。双端已统一到快捷面板和控制中心，保留托盘业务命令。之前的分批启用与旧窗口回退方案已停止使用。下表区分控件验证、模拟状态和实机验收。

## 已执行

| 范围 | 结果及证据边界 |
|---|---|
| Windows 正式工程 | Visual Studio 2022，Release x64，单独的输出与中间目录。构建过程曾报告 CS1668，两个库搜索目录不存在。没有替换运行中的应用。 |
| Windows 测试 | UITransition 通过。UIP3Shell 492 项，UIP4AudioSettings 411 项，UIP4DisplayLayout 330 项，UIP4LinkKvmTransfer 297 项，UIP5DualThemeLive 1342 项，UITheme 3400 项，均通过。 |
| 开关 Base-04 | 在独立 WinUI 窗口通过 IToggleProvider 操作三次，收到关闭、重试关闭、开启三个请求。等待期间开关禁用，视觉与自动化值均保持已确认状态。失败、确认、禁用与恢复可用均未额外发命令。macOS 使用 SwiftUI Toggle 提供辅助功能语义，VoiceOver 待验。 |
| 输入对照 | 同一测试窗口并列标准 WinUI Button、Base-02 按钮与 Base-05 页签。模拟鼠标移入能触发 PointerEntered，但点击标准按钮和主题按钮均未观察到 PointerPressed 或 PointerReleased，模拟 Tab 也未改变焦点。尚无法区分输入工具与窗口环境的影响，不能据此判定实机通过。 |
| 托盘 Shell-03 | 双屏模拟数据。WinUI 原生按钮的 Invoke 按屏幕、协同、音频、屏幕依次执行，选中状态与内容同步。无障碍树可读取按钮及选中状态。模拟指针多次只触发悬停，实体鼠标仍须复测。 |
| 控制中心 Shell-04 | 混合新拟态深色下逐页读取了 15 个路由的标题及内容。检查了概览、屏幕排列、键鼠、文件、音频、启动和主题页面的实际窗口。巡检直接指定路由，未验证每个侧栏入口的鼠标事件。 |
| 外观与主题 Shell-07 | 使用内存中模拟的主机确认。依次激活新拟态、深色、玻璃、浅色，得到预期的四种组合。随后打开新拟态预览，已应用主题仍为玻璃浅色。未写真实用户偏好。 |
| 传输 File-07 | 新增进度测试覆盖零值、已知进度、未知总量、校验、失败及完成。实际跨机传输及浮层点击穿透待验证。 |
| macOS 原生组件 | [首次渲染记录](https://github.com/mokeryes/MiDisplay/actions/runs/50619822506)通过 SwiftUI 离屏渲染、切换、保存、预览隔离和 Core 测试。依据四张样图调整了焦点描边、深色滑块和当前主题卡片。整包构建及验证须查看对应提交的 Build MiDisplay.app 和 Verify app bundle。 |
| macOS 编译兼容 | 将 SoftKvmController 的事件掩码表达式改为显式类型的逐项合并，核对了原有 14 种事件。 |

## 重现 macOS 样图

在 GitHub Actions 手动运行 macOS CI，指定待测分支并开启 `native_ui_review`。也可在 Mac 仓库根目录执行 `bash scripts/test-native-ui-macos.sh`。检查 Liquid Glass 与 Hybrid Neumorphism 各自的浅色、深色图。对比刷新按钮的焦点圈、长屏幕名、亮度手柄、当前主题标记、预览和传输进度。CI 样图保留 7 天。

样图使用正式组件和模拟数据拼成，未启动 AppState。左列为托盘控件及独立传输浮层，右列为控制中心主题卡片。离屏布局无法覆盖真实桌面材质、窗口定位、命中测试或跨机事件。

## 实机复核顺序

1. 退出旧进程，直接启动新编译的应用，确认无需环境变量即可打开新版托盘及全部 15 个页面。再带 `MIDISPLAY_LEGACY_UI=1`、`MIDISPLAY_UI_NEW=0` 和 `MIDISPLAY_UI_BATCHES=0` 复测，三个开关均应无效。macOS 另测 Dock 重开、⌘, 和首次引导进入控制中心。常规验收清除 `MIDISPLAY_UI_THEME`、`MIDISPLAY_UI_THEME_ID` 和 `MIDISPLAY_UI_APPEARANCE`，避免启用主题预览。
2. **T01、T13**。用鼠标点击三个页签、展开画面与控光、打开详情再返回。用 Tab、方向键和空格复测。切换焦点不得切换信号源。检查长名称、断连提示、紧急收回与底部操作。
3. **T15、TH05、TH08、TH10**。切换主题、明暗和跟随系统，关闭预览后重启，核对持久化。窄窗口和大字体下检查主题卡片换行、可滚动区域及按钮可达性。核对减少透明度、高对比度及跨屏缩放。页面刷新保留滚动位置，跨页从顶部开始。
4. **TH06、TH07、TH09、TH12**。分别在调节、快捷键录制、实屏校准、跨机传输与断连期间切换主题。核查任务归属、焦点、读屏反馈、浮层不抢焦点及重连后的最终状态。
5. 在 Mac 上运行 `./test.sh` 和 `./build.sh`，核对原生材质、菜单栏面板、主题预览和独立浮层。按 [实施计划](../../IMPLEMENTATION_PLAN.md) 补齐双端与跨机矩阵后再判定 P6。

隔离预览的设备数据和测试入口仅用于本地复核，未编入正式程序。以上记录不替代发布验收。
