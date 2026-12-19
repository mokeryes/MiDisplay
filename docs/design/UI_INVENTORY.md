# MiDisplay 双端功能与界面清单

**第一阶段 · 现状基线**　[dev · 48eb52a](https://github.com/mokeryes/MiDisplay/tree/48eb52aef1d2fc78e5054d19428184b73d979ba6) · VERSION.txt 为 2.8.0 · [查看迁移对照表](UI_MIGRATION.md)

按用户可执行的操作、可见状态和独立恢复流程划分为 100 个核对项。编号用于对照两份文档，不代表 100 个独立功能或需要新建 100 个控件。以这次提交为准，版本文件不能单独标识开发进度。

## 当前界面地图

| 入口 | macOS | Windows | 查阅编号 |
|---|---|---|---|
| 常驻图标 | 菜单栏左击主面板，右击或 Control 点按模块菜单 | 托盘左击或键盘激活，右击快捷菜单 | E01–E03、E07、K01 |
| 快捷操作 | 菜单栏弹窗和 Dock 主窗口共用主面板内容 | 主面板、右键窗口独立，托盘宿主提供状态 | E04–E10、D01–D13、C04、F04、A01–A11 |
| 设置 → 显示器与排列 | 统一画布、屏幕列表、智能屏或普通屏详情 | 画布、物理尺寸跨屏、屏幕列表和详情 | D14–D27、L01–L08 |
| 设置 → 多机协同 | 连接请求、当前对端、信任设备、排列跳转、共享控制、共享屏 | 连接与信任、排列跳转、防火墙、输入服务、共享控制 | L09、N、K、C、F01 |
| 设置 → 音频输入输出 | 托盘视图、回声消除、虚拟麦克风、音量键 | 同类偏好，状态与托盘宿主同步 | A01–A02、A12–A14 |
| 设置 → 通用与快捷键 | 登录项、Dock、权限引导、亮度键、关于与维护 | 自启、亮度快捷键、更新与日志 | S01–S05、S08–S11 |
| 独立反馈或系统窗口 | 实屏标尺、识别、HUD、边缘提示、传输胶囊、权限引导、确认框及文件选择器 | 实屏标尺、识别、HUD、边缘提示、传输胶囊、目录及保存对话框 | L05–L08、K07–K08、F01、F08、S01、S07、S10 |

当前主面板按条件纵向组合显示器、传输、音频和物理屏等内容。**屏幕、协同、音频三个快捷页和控制中心侧栏属于迁移建议**。两端设置现为四个页签。音频的线路编辑主要在主面板，设置页负责视图与偏好。

## 取证范围与读法

- 静态核对双端应用界面、菜单、显示条件、事件处理和相关状态逻辑。未运行应用，未连接实机或进行双机测试。下表记录代码路径，实际可见性取决于平台、硬件、权限和连接状态。
- 每格末尾链接为该提交中的主要实现位置，复杂流程可能跨多个文件。行号按固定提交计算。破折号表示在本次范围内未找到对应入口，不能据此判定底层不支持。未把规格书、历史截图或旧配置字段当成已上线控件。
- 仅盘点 macOS 和 Windows 客户端。包含从客户端触发的显示器端部署、输入服务和应用内更新。安装器界面、Android 服务内部逻辑、构建发布脚本与第三方系统设置页不单独计数。
- 读代码时可从 [macOS 面板显隐](../../macos/Sources/Core/MenuBarPanelPlacement.swift#L26)、[Windows 主面板状态](../../windows/MainWindow.cpp#L2033)、[Windows 托盘快照](../../windows/TrayProtocol.h#L489) 进入。实屏识别另见 [macOS 识别浮层](../../macos/Sources/App/DisplayIdentifierOverlay.swift#L148) 和 [Windows 多屏识别](../../windows/VolumeHud.cpp#L203)。

## 分类索引

[应用入口与窗口（10）](#group-E) · [屏幕控制与连接（27）](#group-D) · [排列、识别与实屏校准（9）](#group-L) · [多机连接与共享显示器（8）](#group-N) · [键鼠共享与跨屏反馈（8）](#group-K) · [剪贴板（4）](#group-C) · [文件传输（8）](#group-F) · [音频路由、混音与设备（15）](#group-A) · [通用、权限、快捷键与维护（11）](#group-S)

<a id="group-E"></a>

## E 应用入口与窗口

| 编号 | 功能 | macOS 现状与源码 | Windows 现状与源码 |
|---|---|---|---|
| <a id="E01"></a>E01 | 呼出与收起 | 点击菜单栏图标，点外部收起 [MenuBarController L224](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/MenuBarController.swift#L224) | 托盘左键或键盘激活，双击去重 [TrayIcon L568](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/TrayIcon.cpp#L568) |
| <a id="E02"></a>E02 | 右键菜单 | 右键或 Control 点按，与主面板原位切换 [MenuBarController L242](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/MenuBarController.swift#L242) | 右键菜单及原生菜单路径 [TrayIcon L593](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/TrayIcon.cpp#L593) |
| <a id="E03"></a>E03 | 常驻状态 | 图标及提示反映传输、暂停、跨屏与锁定 [MenuBarController L128](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/MenuBarController.swift#L128) | 图标反映在线、传输和跨屏，箭头闪烁 [TrayIcon L287](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/TrayIcon.cpp#L287) |
| <a id="E04"></a>E04 | 独立主窗口与应用菜单 | Dock 重开、显示主窗口、编辑、窗口、关于等命令 [MonitorSwitchApp L101](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/MonitorSwitchApp.swift#L101) | — |
| <a id="E05"></a>E05 | 主面板头部 | 当前屏、数量、连接信息、测速刷新、设置 [PanelContent L207](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L207) | 标题、连接摘要、测速刷新、设置 [MainWindow L584](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L584) |
| <a id="E06"></a>E06 | 无外接屏 | 显示设置、权限引导入口 [PanelContent L1040](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L1040) | 空态卡、打开设置 [MainWindow L662](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L662) |
| <a id="E07"></a>E07 | 面板模块开关 | 画面与控光、音频路由、屏幕开关、显示拓扑 [MenuBarController L761](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/MenuBarController.swift#L761) | 画面与控光、物理屏幕对应、音频路由 [ContextMenuWindow L374](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/ContextMenuWindow.cpp#L374) |
| <a id="E08"></a>E08 | 设置导航 | 四页签，按指定页打开 [SettingsView L5](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/SettingsView.swift#L5) | 四页签，支持协同与音频直达 [SettingsWindow L637](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L637) |
| <a id="E09"></a>E09 | 面板尺寸与定位 | 按可用高度滚动，弹窗跟随菜单栏 [MenuBarController L606](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/MenuBarController.swift#L606) | 高度上限、缩放与锚点定位 [MainWindow L4141](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L4141) |
| <a id="E10"></a>E10 | 退出和恢复 | 退出前恢复屏幕与色彩曲线 [MonitorSwitchApp L53](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/MonitorSwitchApp.swift#L53) | 退出命令和托盘宿主清理，另有崩溃恢复路径 [TrayHost L167](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/TrayHost.cpp#L167) |

<a id="group-D"></a>

## D 屏幕控制与连接

| 编号 | 功能 | macOS 现状与源码 | Windows 现状与源码 |
|---|---|---|---|
| <a id="D01"></a>D01 | 选择显示器 | 智能屏、普通外接屏与内置屏分支 [PanelContent L296](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L296) | 外接屏切换，内置亮度独立显示 [MainWindow L2098](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L2098) |
| <a id="D02"></a>D02 | 内置屏亮度 | 原生亮度滑块 [PanelContent L1865](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L1865) | WMI 亮度卡，设置列表内置行只读 [MainWindow L384](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L384) |
| <a id="D03"></a>D03 | 外接亮度与背光 | 智能屏背光及普通屏硬件或软件亮度 [PanelContent L1215](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L1215) | 按控制通道显示背光、亮度与软件标记 [MainWindow L2054](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L2054) |
| <a id="D04"></a>D04 | 对比度 | 支持的普通外接屏 [PanelContent L2254](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L2254) | 按能力显示硬件对比度 [MainWindow L2120](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L2120) |
| <a id="D05"></a>D05 | 显示器音量与静音 | 混音器可见时隐藏传统音量 [PanelContent L108](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L108) | 同时依赖设备能力和音频卡显隐 [MainWindow L2077](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L2077) |
| <a id="D06"></a>D06 | 画面与精密控光 | 智能屏展开画面模式、HDR 提示与控光 [PanelContent L1370](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L1370) | 标准、游戏、电影及关低中高控光，HDR 标识 [MainWindow L1513](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L1513) |
| <a id="D07"></a>D07 | 智能屏切源 | 输入口、当前源、切换中、主机标记 [PanelContent L1649](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L1649) | 信号源按钮、当前源、已连接主机提示 [MainWindow L3301](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L3301) |
| <a id="D08"></a>D08 | 多屏同步切源 | 多屏同步开关与在线目标判断 [PanelContent L1179](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L1179) | 同步切源胶囊及状态 [MainWindow L3202](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L3202) |
| <a id="D09"></a>D09 | 普通屏切源 | 本机锚定端口、单向切换提示、对端匹配 [PanelContent L2078](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L2078) | 按 DDC 能力显示端口与中继 [MainWindow L3464](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L3464) |
| <a id="D10"></a>D10 | 屏幕软断开与恢复 | 按屏开关、至少留一屏、全部开启 [PanelContent L412](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L412) | 物理屏幕列表与选中屏软断开快捷操作 [MainWindow L2160](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L2160) |
| <a id="D11"></a>D11 | 显示拓扑重建 | 探测、外接屏未就绪、重建进度和结果 [PanelContent L523](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L523) | — |
| <a id="D12"></a>D12 | 屏幕保护与恢复 | 启动恢复、拔线后防全黑、合盖条件 [AppState L1679](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AppState.swift#L1679) | 托盘宿主异常清理 [TrayHost L167](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/TrayHost.cpp#L167) |
| <a id="D13"></a>D13 | 物理屏对应关系 | 符合条件时互换两台屏幕对应 [PanelContent L394](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L394) | 物理屏幕卡互换对应 [MainWindow L1680](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L1680) |
| <a id="D14"></a>D14 | 屏幕目录与详情 | 主屏、内置、随航或虚拟、外接、历史配置 [SettingsView L546](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/SettingsView.swift#L546) | 内置只读、外接、异机占用、离线配置 [SettingsWindow L2182](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L2182) |
| <a id="D15"></a>D15 | 命名与离线配置 | 命名、未连接详情、重连、删除确认 [SettingsView L1361](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/SettingsView.swift#L1361) | 命名、手动添加与删除配置 [SettingsWindow L3114](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L3114) |
| <a id="D16"></a>D16 | 局域网扫描 | 扫描无线 ADB 屏，待分配 IP 池 [SettingsView L492](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/SettingsView.swift#L492) | 扫描 IP、待分配池、手动添加 [SettingsWindow L2831](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L2831) |
| <a id="D17"></a>D17 | 绑定与解绑 | 拖放绑定、转移或互换、解绑 [SettingsView L737](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/SettingsView.swift#L737) | 点击或拖放、转移或互换、解绑 [SettingsWindow L4695](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L4695) |
| <a id="D18"></a>D18 | 无线 ADB | 启用、地址、连接测试、本地网络权限、重启重试 [SettingsView L936](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/SettingsView.swift#L936) | 启用、地址与可选端口、连接测速 [SettingsWindow L3243](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L3243) |
| <a id="D19"></a>D19 | 蓝牙自动部署 | 通过 ADB 一键配置与进度 [SettingsView L1213](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/SettingsView.swift#L1213) | 部署、失败重试、成功提示 [SettingsWindow L4938](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L4938) |
| <a id="D20"></a>D20 | 蓝牙手动配对 | 扫描或停止、设备 ID、Token、保存 [SettingsView L1085](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/SettingsView.swift#L1085) | 高级扫描、短 ID、地址、凭据、保存 [SettingsWindow L3619](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L3619) |
| <a id="D21"></a>D21 | 连接状态与修复 | 蓝牙、Wi-Fi、鉴权失败、ADB 同步修复 [PanelContent L1500](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L1500) | 连接状态、面板修复横幅及进度 [MainWindow L3040](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L3040) |
| <a id="D22"></a>D22 | 外部链接配置 | midisplay 与旧 monitorswitch 协议，目标确认与取消 [AppState L2679](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AppState.swift#L2679) | — |
| <a id="D23"></a>D23 | 硬件能力检测 | 重新探测、原生或盲写亮度、能力清单 [ExternalDisplaySettingsDetailView L185](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/ExternalDisplaySettingsDetailView.swift#L185) | 重探 DDC 与当前通道标识 [SettingsWindow L3860](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L3860) |
| <a id="D24"></a>D24 | 软件调光 | Gamma、强制 Alpha 遮罩与触发原因 [ExternalDisplaySettingsDetailView L259](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/ExternalDisplaySettingsDetailView.swift#L259) | 强制软件调光、Alpha 遮罩及 HDR 标识 [SettingsWindow L3892](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L3892) |
| <a id="D25"></a>D25 | 自定义输入端口 | 命名、添加、移除、还原默认、端口预设 [ExternalDisplaySettingsDetailView L476](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/ExternalDisplaySettingsDetailView.swift#L476) | 自定义名称、16 位值及专有端口 [SettingsWindow L4107](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L4107) |
| <a id="D26"></a>D26 | 安全端口学习 | 排除锚定口、试切、确认并保存 [ExternalDisplaySettingsDetailView L604](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/ExternalDisplaySettingsDetailView.swift#L604) | 候选端口、单机风险确认、测试与加入 [SettingsWindow L4294](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L4294) |
| <a id="D27"></a>D27 | 兼容性报告 | 复制脱敏报告，通用页亦有入口 [ExternalDisplaySettingsDetailView L769](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/ExternalDisplaySettingsDetailView.swift#L769) | 复制及导出 Markdown [SettingsWindow L4578](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L4578) |

<a id="group-L"></a>

## L 排列、识别与实屏校准

| 编号 | 功能 | macOS 现状与源码 | Windows 现状与源码 |
|---|---|---|---|
| <a id="L01"></a>L01 | 等比画布 | 显示器与排列页复用统一画布组件 [PeerSettingsView L617](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PeerSettingsView.swift#L617) | 显示器页显示本机与协同主机画布 [SettingsWindow L1871](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L1871) |
| <a id="L02"></a>L02 | 拖动粗排 | 毫米坐标、吸附、松手消除重叠 [PeerSettingsView L801](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PeerSettingsView.swift#L801) | 磁吸、消重叠、提交布局 [SettingsWindow L8615](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L8615) |
| <a id="L03"></a>L03 | 物理尺寸修正 | 输入对角线英寸、应用、还原 EDID [ExternalDisplaySettingsDetailView L379](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/ExternalDisplaySettingsDetailView.swift#L379) | 估算、手动锁定、恢复 EDID [SettingsWindow L3976](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L3976) |
| <a id="L04"></a>L04 | 按物理尺寸跨屏 | 开关，PPI 差值推荐 [SettingsView L380](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/SettingsView.swift#L380) | 本机接缝重映射开关 [SettingsWindow L2038](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L2038) |
| <a id="L05"></a>L05 | 屏幕识别 | 全部识别和指定屏识别 [SettingsView L432](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/SettingsView.swift#L432) | 全部、单屏及面板识别 [MainWindow L1722](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L1722) |
| <a id="L06"></a>L06 | 校准入口 | 画布、右键及面板底部校准入口 [PanelContent L1004](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L1004) | 画布、物理屏卡、右键菜单 [ContextMenuWindow L999](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/ContextMenuWindow.cpp#L999) |
| <a id="L07"></a>L07 | 实屏标尺 | 辅助线、接缝滑块、完成按钮 [ScreenCalibrationOverlay L1190](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/ScreenCalibrationOverlay.swift#L1190) | 实屏毫米标尺、辅助线与完成 [ScreenCalibrationOverlay L2363](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/ScreenCalibrationOverlay.cpp#L2363) |
| <a id="L08"></a>L08 | 校准退出与中断 | 单 Esc 退出、放弃未松手草稿、已提交结果保留 [ScreenCalibrationController L258](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/ScreenCalibrationController.swift#L258) | 校准时优先截获单 Esc [SoftKvmEngine L4719](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SoftKvmEngine.cpp#L4719) |
| <a id="L09"></a>L09 | 协同页返回排列 | 前往排列快捷行 [PeerSettingsView L548](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PeerSettingsView.swift#L548) | 前往排列 [SettingsWindow L7752](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L7752) |

<a id="group-N"></a>

## N 多机连接与共享显示器

| 编号 | 功能 | macOS 现状与源码 | Windows 现状与源码 |
|---|---|---|---|
| <a id="N01"></a>N01 | 发现与手动连接 | 扫描附近设备、选择或输入 IP [PeerSettingsView L285](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PeerSettingsView.swift#L285) | 扫描、手动 IPv4 或 IPv6、无效地址提示 [SettingsWindow L7428](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L7428) |
| <a id="N02"></a>N02 | 接收连接请求 | 协同页待确认横幅、允许或拒绝 [PeerSettingsView L49](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PeerSettingsView.swift#L49) | 协同页请求卡、允许或拒绝 [SettingsWindow L7240](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L7240) |
| <a id="N03"></a>N03 | 当前连接 | 主机、链路、回报率、重连与断开 [PeerSettingsView L200](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PeerSettingsView.swift#L200) | 有线或无线、地址、回报率、断开及高延迟建议 [SettingsWindow L7307](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L7307) |
| <a id="N04"></a>N04 | 信任记录 | 当前设备过滤、已信任设备切换和移除 [PeerSettingsView L449](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PeerSettingsView.swift#L449) | 当前槽位、切换连接、移除 [SettingsWindow L7630](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L7630) |
| <a id="N05"></a>N05 | 自动重连与链路回退 | 有线中断后尝试无线等路径 [PeerLinkController L1772](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PeerLinkController.swift#L1772) | 连接监督与自动重连 [PeerLink L2498](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/PeerLink.cpp#L2498) |
| <a id="N06"></a>N06 | 共享屏接力切回 | 共享显示器卡，双机接力切回入口 [PeerSettingsView L572](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PeerSettingsView.swift#L572) | 协同页切回与 DDC 中继按钮 [MainWindow L3606](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L3606) |
| <a id="N07"></a>N07 | 异机占用避让 | 异机占用后的断开策略 [AppState L1880](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AppState.swift#L1880) | 临时断开状态与切回恢复 [SettingsWindow L3212](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L3212) |
| <a id="N08"></a>N08 | 防火墙配置 | — | 协同端口放行、处理中、已放行 [SettingsWindow L7831](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L7831) |

<a id="group-K"></a>

## K 键鼠共享与跨屏反馈

| 编号 | 功能 | macOS 现状与源码 | Windows 现状与源码 |
|---|---|---|---|
| <a id="K01"></a>K01 | 跨屏会话控制 | 右键等待、恢复跨屏、锁定或解锁 [MenuBarController L835](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/MenuBarController.swift#L835) | 右键开启或关闭跨屏，活动时可锁定或解锁 [ContextMenuWindow L1033](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/ContextMenuWindow.cpp#L1033) |
| <a id="K02"></a>K02 | 快捷键录制 | 默认 Control + Command + K，可录制、取消、恢复 [PeerSettingsView L1290](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PeerSettingsView.swift#L1290) | 默认 Ctrl + Alt + K，录制与冲突检查 [SettingsWindow L7962](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L7962) |
| <a id="K03"></a>K03 | 共享输入与边缘穿越 | 根据焦点与锁定状态处理穿越、返回及按键 [SoftKvmController L799](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/SoftKvmController.swift#L799) | 跨屏、双端鼠标与键盘事件处理 [SoftKvmEngine L5726](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SoftKvmEngine.cpp#L5726) |
| <a id="K04"></a>K04 | 按键映射说明 | 同构直通或跨系统映射只读说明 [PeerSettingsView L1186](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PeerSettingsView.swift#L1186) | 静态 Option → Win、Cmd → Alt 说明 [SettingsWindow L8069](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L8069) |
| <a id="K05"></a>K05 | 切源跟随焦点 | 切源自动跟随焦点开关 [PeerSettingsView L1179](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PeerSettingsView.swift#L1179) | 相同选项 [SettingsWindow L8075](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L8075) |
| <a id="K06"></a>K06 | 权限与高权限输入 | 辅助功能授权提示与跳转 [PeerSettingsView L1159](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PeerSettingsView.swift#L1159) | 系统输入服务启用、禁用、更新与高权限拦截提示 [SettingsWindow L8113](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L8113) |
| <a id="K07"></a>K07 | 紧急收回 | 三次 Esc 收回后可用主快捷键恢复 [SoftKvmController L802](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/SoftKvmController.swift#L802) | 三次 Esc 紧急释放与通知 [SoftKvmEngine L4755](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SoftKvmEngine.cpp#L4755) |
| <a id="K08"></a>K08 | 跨屏视觉反馈 | 近边辉光、文件拖拽随行徽标 [CursorPortalOverlay L755](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/CursorPortalOverlay.swift#L755) | 边缘与提示浮层 [CursorPortalOverlay L21](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/CursorPortalOverlay.cpp#L21) |

<a id="group-C"></a>

## C 剪贴板

| 编号 | 功能 | macOS 现状与源码 | Windows 现状与源码 |
|---|---|---|---|
| <a id="C01"></a>C01 | 共用开关 | 剪贴板共用与文件拖拽同一开关 [PeerSettingsView L1197](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PeerSettingsView.swift#L1197) | 剪贴板与文件共享同一开关 [SettingsWindow L8216](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L8216) |
| <a id="C02"></a>C02 | 文字与图片 | 文件优先，其次 PNG 或 TIFF，再取纯文本，防回环 [ClipboardSyncController L699](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/ClipboardSyncController.swift#L699) | PNG、位图转换、Unicode 文本 [ClipboardAndFileSync L2390](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/ClipboardAndFileSync.cpp#L2390) |
| <a id="C03"></a>C03 | 文件与文件夹索引 | 先同步待粘贴索引，Cmd + V 触发接收 [ClipboardSyncController L775](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/ClipboardSyncController.swift#L775) | 待粘贴提示、Ctrl + V 触发 [MainWindow L2638](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L2638) |
| <a id="C04"></a>C04 | 待粘贴操作 | 数量、清除索引、粘贴至默认目录 [PanelContent L625](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L625) | 待粘贴横幅、粘贴至默认目录 [MainWindow L2685](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L2685) |

<a id="group-F"></a>

## F 文件传输

| 编号 | 功能 | macOS 现状与源码 | Windows 现状与源码 |
|---|---|---|---|
| <a id="F01"></a>F01 | 接收目录 | 选择文件夹、在访达打开 [PeerSettingsView L1204](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PeerSettingsView.swift#L1204) | 选择目录、打开资源管理器 [SettingsWindow L8238](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L8238) |
| <a id="F02"></a>F02 | 落点解析与回退 | 访达、桌面、非访达应用，自动化权限不足时回退 [ClipboardSyncController L910](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/ClipboardSyncController.swift#L910) | 未识别落点时提示存至默认目录 [MainWindow L2785](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L2785) |
| <a id="F03"></a>F03 | 跨机拖拽 | 双向拖拽会话与普通剪贴板隔离 [ClipboardSyncController L175](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/ClipboardSyncController.swift#L175) | 拖动会话监控与文件同步 [WinDragSessionMonitor L1](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/WinDragSessionMonitor.cpp#L1) |
| <a id="F04"></a>F04 | 并行任务列表 | 主面板逐项显示发送与接收进度 [PanelContent L675](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L675) | 任务汇总、计算大小、传输与暂停 [MainWindow L2723](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L2723) |
| <a id="F05"></a>F05 | 任务操作 | 逐项暂停、继续、取消 [PanelContent L753](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L753) | 逐项暂停、继续、取消 [MainWindow L2940](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L2940) |
| <a id="F06"></a>F06 | 落盘与失败 | 完成、失败与回退提示 [PanelContent L854](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L854) | 同名处理、空间不足、校验失败和清理 [ClipboardAndFileSync L1347](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/ClipboardAndFileSync.cpp#L1347) |
| <a id="F07"></a>F07 | 结果定位 | 在访达中显示、关闭提示 [PanelContent L870](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/PanelContent.swift#L870) | 打开定位或目录 [MainWindow L2996](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/MainWindow.cpp#L2996) |
| <a id="F08"></a>F08 | 传输胶囊 | 进度、逐项操作、溢出跳转 [TransferCapsuleView L70](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/TransferCapsuleView.swift#L70) | 非激活浮窗、任务控制及溢出汇总 [TransferCapsuleHud L804](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/TransferCapsuleHud.cpp#L804) |

<a id="group-A"></a>

## A 音频路由、混音与设备

| 编号 | 功能 | macOS 现状与源码 | Windows 现状与源码 |
|---|---|---|---|
| <a id="A01"></a>A01 | 音频卡显隐 | 右键及音频设置共用开关 [AudioSettingsPaneView L62](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AudioSettingsPaneView.swift#L62) | 右键及音频设置共用开关 [SettingsWindow L5443](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L5443) |
| <a id="A02"></a>A02 | 视图偏好 | 托盘视图三选一，面板视图名跳设置 [AudioSettingsPaneView L29](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AudioSettingsPaneView.swift#L29) | 同三种视图与设置跳转 [SettingsWindow L5299](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L5299) |
| <a id="A03"></a>A03 | 折叠摘要 | 主音量、静音、活动输出、回声消除状态 [AudioMixerDeckView L460](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AudioMixerDeckView.swift#L460) | 主输出、静音、活跃数量、默认或无输出 [AudioMixerDeckControl L1437](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/AudioMixerDeckControl.cpp#L1437) |
| <a id="A04"></a>A04 | 在线设备快捷列表 | 麦克风和输出列表、使用中与未使用 [AudioMixerDeckView L513](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AudioMixerDeckView.swift#L513) | 在线输入与输出、空列表提示 [AudioMixerDeckControl L1659](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/AudioMixerDeckControl.cpp#L1659) |
| <a id="A05"></a>A05 | 场景磁带 | 翻面、编辑音源、断开与完成 [AudioRouterTapeView L72](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AudioRouterTapeView.swift#L72) | 磁带翻面、选择线路、断开全部与完成 [AudioMixerDeckControl L2547](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/AudioMixerDeckControl.cpp#L2547) |
| <a id="A06"></a>A06 | 触点矩阵 | 行是输出、列是主机，交点接通或断开 [AudioRouterMatrixView L38](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AudioRouterMatrixView.swift#L38) | 矩阵、已接通但静音等状态 [AudioMixerDeckControl L2858](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/AudioMixerDeckControl.cpp#L2858) |
| <a id="A07"></a>A07 | 监听转盘 | 切换聚焦设备、旋转调音、单击静音、微调 [AudioRouterDialView L45](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AudioRouterDialView.swift#L45) | 设备横移、转盘、正负 1% 和路由按钮 [AudioMixerDeckControl L3288](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/AudioMixerDeckControl.cpp#L3288) |
| <a id="A08"></a>A08 | 主机音源 | 逐主机调音、静音与接入输出 [AudioRouterTapeView L37](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AudioRouterTapeView.swift#L37) | 单击静音、横向拖动调音 [AudioMixerDeckControl L1862](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/AudioMixerDeckControl.cpp#L1862) |
| <a id="A09"></a>A09 | 输出设备与有效读数 | 选择输出路径、有效输出读数与空态 [AudioMixerDeckView L1499](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AudioMixerDeckView.swift#L1499) | 输出端调音、有效读数与无输出 [AudioMixerDeckControl L4276](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/AudioMixerDeckControl.cpp#L4276) |
| <a id="A10"></a>A10 | 麦克风选择与增益 | 选择输入、增益、静音、未检测到设备 [AudioMixerDeckView L1093](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AudioMixerDeckView.swift#L1093) | 当前输入、展开、拖动增益与静音 [AudioMixerDeckControl L3735](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/AudioMixerDeckControl.cpp#L3735) |
| <a id="A11"></a>A11 | 分发麦克风 | 按接收主机选择，显示未发送和发送目标 [AudioMixerDeckView L1343](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AudioMixerDeckView.swift#L1343) | 发送至主机的开关列表 [AudioMixerDeckControl L4216](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/AudioMixerDeckControl.cpp#L4216) |
| <a id="A12"></a>A12 | 自动回声消除 | 开关及运行中提示 [AudioSettingsPaneView L92](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AudioSettingsPaneView.swift#L92) | 开关与实际启用提示 [SettingsWindow L5479](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L5479) |
| <a id="A13"></a>A13 | 虚拟麦克风 | 驱动检测、获取、重新检测 [AudioSettingsPaneView L134](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AudioSettingsPaneView.swift#L134) | 未检测、获取、重检、就绪 [SettingsWindow L5525](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L5525) |
| <a id="A14"></a>A14 | 接管音量键 | 开关、Option 使用系统音量、权限入口 [AudioSettingsPaneView L185](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AudioSettingsPaneView.swift#L185) | 开关、统一调节已接入音源的输出、保存错误 [SettingsWindow L5533](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L5533) |
| <a id="A15"></a>A15 | 耳机断连保护 | 触发时静音并提示防外放 [AudioMixerCoordinator L2067](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AudioMixerCoordinator.swift#L2067) | 自动静音与 HUD 通知 [AppState L11990](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/AppState.cpp#L11990) |

<a id="group-S"></a>

## S 通用、权限、快捷键与维护

| 编号 | 功能 | macOS 现状与源码 | Windows 现状与源码 |
|---|---|---|---|
| <a id="S01"></a>S01 | 系统权限引导 | 辅助功能、本地网络、蓝牙，稍后设置、授权、重检和进入显示器设置 [OnboardingView L109](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/OnboardingView.swift#L109) | — |
| <a id="S02"></a>S02 | 登录启动 | 登录时启动、打开登录项、重检 [SettingsView L2368](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/SettingsView.swift#L2368) | 开机自启、读取或变更失败提示 [SettingsWindow L5858](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L5858) |
| <a id="S03"></a>S03 | Dock 可见性 | 在 Dock 中显示应用图标 [SettingsView L2422](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/SettingsView.swift#L2422) | — |
| <a id="S04"></a>S04 | 亮度键与目标 | 接管 F1 / F2，跟随鼠标、面板选中、固定显示器 [SettingsView L2458](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/SettingsView.swift#L2458) | 跟随鼠标、面板选中、全部同步 [SettingsWindow L5913](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L5913) |
| <a id="S05"></a>S05 | 亮度快捷键录制 | — | 亮度增减录制、清除、Esc 取消及注册失败 [SettingsWindow L5931](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L5931) |
| <a id="S06"></a>S06 | 亮度键长按熄屏 | 亮度 1 时重新长按减亮，倒计时与按键唤醒 [BrightnessScreenOffStateMachine L3](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/Core/BrightnessScreenOffStateMachine.swift#L3) | 对应按键状态机、倒计时与唤醒 [BrightnessScreenOff L169](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/BrightnessScreenOff.h#L169) |
| <a id="S07"></a>S07 | 媒体键反馈 | 音量、静音、亮度反馈及屏幕识别相关视图 [VolumeHUD L4](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/VolumeHUD.swift#L4) | 按 DPI 绘制音量、静音等 HUD [VolumeHud L1146](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/VolumeHud.cpp#L1146) |
| <a id="S08"></a>S08 | 版本与检查更新 | 关于、当前版本、检查、最新或发现新版、日志 [SettingsView L2601](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/SettingsView.swift#L2601) | 软件更新、当前版本、检查与更新日志 [SettingsWindow L6629](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L6629) |
| <a id="S09"></a>S09 | 下载、校验及安装 | 进度、取消、签名和完整性校验、覆盖重启 [SettingsView L2679](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/SettingsView.swift#L2679) | 下载与取消、SHA-256 校验、启动静默安装 [SettingsWindow L6763](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L6763) |
| <a id="S10"></a>S10 | 签名差异确认 | 警告、继续更新或取消 [AppState L3006](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/AppState.swift#L3006) | — |
| <a id="S11"></a>S11 | 诊断日志 | 用量、详细日志、打开目录、导出、清空 [SettingsView L2785](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/macos/Sources/App/SettingsView.swift#L2785) | 同类操作及导出结果 [SettingsWindow L5985](https://github.com/mokeryes/MiDisplay/blob/48eb52aef1d2fc78e5054d19428184b73d979ba6/windows/SettingsWindow.cpp#L5985) |
