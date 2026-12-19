# MiDisplay · Liquid Glass 与混合新拟态交互原型

第十一阶段已按 [P0 复测记录](../../docs/design/P0_REVIEW.md) 修订，双主题共用一个离线文件，保留第七阶段文件名。下载或双击 [MiDisplay-Liquid-Glass.html](./MiDisplay-Liquid-Glass.html) 即可离线操作。建议使用桌面 Chrome，以 1440 × 900 或更大的窗口开始体验。顶部菜单栏提供原型演示入口，右侧可切换平台和明暗外观。

[浅色桌面概览](./overview.jpg) · [深色托盘音频页](./dark.jpg)

## 双主题与独立预览

打开控制中心左下角「外观与主题」，点选「混合新拟态」或「Liquid Glass」即时应用。首次默认 Liquid Glass 并跟随系统。两种主题都支持跟随系统、浅色和深色。恢复外观默认值会回到 Liquid Glass 并跟随系统。

[主题选择](./themes.jpg) · [混合新拟态浅色概览](./hybrid.jpg) · [深色音频旋钮](./hybrid-dark.jpg) · [深色快捷面板](./hybrid-tray.jpg)

混合新拟态用平面侧栏和分区承载信息，按钮、开关、滑轨与音频旋钮采用上左侧入光的凸起和内凹效果。选中项保留文字、勾选或高对比填充。进度条保持平面，便于和可拖动的滑杆区分。

两种外观沿用 [信息架构](../../docs/design/INFORMATION_ARCHITECTURE.md)、[交互规则](../../docs/design/INTERACTION.md) 和 [组件规范](../../docs/design/COMPONENTS.md) 中的同一组入口、操作和状态。按 [主题架构](../../docs/design/THEME.md) 将主题与明暗偏好分开保存。页面级主题属性驱动样式层，切换主题时保留现有控件和任务。无效主题先尝试上次成功记录，再回退到 Liquid Glass。

点击主题卡立即发起应用。卡片下方“预览”使用独立样例，可切换明暗并关闭，不影响当前主题。点击“模拟异常”，选择下次准备失败、窗口确认超时或保存失败，再选择另一主题查看回退。

[查看独立预览](./preview.jpg)

### 回归测试

在本目录使用安装了 Playwright 和 Chrome 的 Node.js 环境运行 `node bundle.cjs`，再运行 `node verify.cjs`。测试读取生成的离线 HTML，阻断 HTTP 和 HTTPS。默认使用临时浏览器上下文。视觉对照和原生实测另行记录。

### 换肤验证

在 Windows Chrome 中禁用网络请求，在文件传输中恢复任务，切换主题并演练失败。确认任务进度继续增加，失败时保留原有主题。另验证了刷新恢复主题与深色模式、模拟系统明暗变化及恢复默认值。刷新会重置模拟业务数据。

## 推荐试用路径

| 入口 | 操作与观察重点 |
| --- | --- |
| 控制中心 → 桌面概览 | 概览只读。点击显示器进入详情调亮度，返回概览核对数值。点击任务摘要查看传输。 |
| 快捷面板 | 切换屏幕、协同、音频三页。试用剪贴板共享开关，展开音频路由，查看控制中心对应设置。 |
| 排列与校准 | 拖动显示器，打开实屏标尺，用方向键微调，按 Esc 退出。 |
| 浮层演示 | 依次查看识别屏幕、亮度与音量反馈、跨屏边缘提示和文件传输浮窗。试着暂停任务，取消前检查确认提示。 |
| 外观与主题 | 选择跟随系统、浅色或深色，保持窗口打开观察切换，再刷新检查外观记忆。浏览器需允许本地存储。 |
| 模拟场景 | 在不同设备状态下查看控件可用性、提示和恢复入口。切换平台观察窗口控件和快捷键差异。可模拟拔出外屏、无音频设备及配对请求。 |

## Apple 官方设计依据

| 资料 | 在 MiDisplay 中的取舍 |
| --- | --- |
| [Materials](https://developer.apple.com/design/human-interface-guidelines/materials) · [Meet Liquid Glass](https://developer.apple.com/videos/play/wwdc2025/219/) | 玻璃集中在侧栏、工具栏和短时浮层。侧栏透出壁纸色调，读数、列表和路由矩阵使用稳定底色，减少叠层干扰。 |
| [Get to know the new design system](https://developer.apple.com/videos/play/wwdc2025/356/) | 窗框与内嵌侧栏采用同心圆角。相关工具按组收拢，连续参数保留可精调的滑杆和数值。 |
| [Build an AppKit app with the new design](https://developer.apple.com/videos/play/wwdc2025/310/) · [Designing for macOS](https://developer.apple.com/design/human-interface-guidelines/designing-for-macos/) | 悬浮导航与内容分层，页面工具随任务变化。桌面排列支持直接拖动和校准时的键盘微调。 |
| [The menu bar](https://developer.apple.com/design/human-interface-guidelines/the-menu-bar) | 把高频调节放入托盘弹出面板，为需要长时间操作的任务保留控制中心入口。 |

## 验证范围

依据 [前六阶段设计文档](../../docs/design/) 和 [验收规范](../../docs/design/ACCEPTANCE.md) 制作。在 Windows 的 Chrome 中阻断网络请求后测试了独立 HTML 的托盘三页、信号源、校准退出、传输暂停与取消、音频路由和深色偏好刷新。另检查了 1440 × 820、1024 × 820 和 390 × 820 下两种平台外观与深浅模式的页面及托盘横向溢出。

所有设备、权限、文件、音频和连接均为模拟数据。独立浮层限定在浏览器视口内。CSS 和 Canvas 近似呈现玻璃光照与透色。原生折射、系统级窗口行为、主题包加载、双端性能与 100 项功能的逐项验收仍需在后续原生实现中验证。

## 维护

直接打开 [index.html](./index.html) 可调试分文件版本。基础和玻璃样式在 style.css，主题选择器与混合新拟态样式在 soft.css，桌面绘制在 art.js，交互在 app.js，Lucide 图标和许可在 icons.js。修改后在本目录执行 `node bundle.cjs` 重新生成离线单文件。
