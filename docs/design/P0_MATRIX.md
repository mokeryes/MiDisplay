# P0 双端功能与组件核对矩阵

> 历史基线。文中原型行号指向[修订前的脚本快照](p0-evidence/app.js.txt)。原始判定保留，本次更新见[第十一阶段复测](P0_REVIEW.md)。

[回到基线报告](P0_BASELINE.md) · [第一阶段原始证据](UI_INVENTORY.md) · [迁移断言](UI_MIGRATION.md) · [组件契约](COMPONENTS.md) · [主题映射](THEME.md#mapping)

基线 `48eb52a`。按第九阶段主责批次收录全部 100 项。左右两列为现有源码入口，点行号可复查。横线表示清单中没有对应入口，不能直接用于豁免底层能力。迁移目标按原对照表简写，导航细节以信息架构为准。主要组件是拟迁移归属，不表示已完成原生封装。

**原型标记**按本次最需处理的事项单选，点击标记打开对应实现或最接近的示例入口。“演”有模拟路径，需核对真实状态。“差”有影响实现的差异。“缺”未见对应完整入口。“原”依赖原生环境，网页不足以判定。标记不代表通过率。两端各行的原生实测初始结果均为未执行，后续按[正式模板](ACCEPTANCE.md#report)分设备留证。

[E 入口与窗口](#E) · [D 屏幕控制与连接](#D) · [L 排列与实屏校准](#L) · [N 多机连接与共享屏](#N) · [K 键鼠共享](#K) · [C 剪贴板](#C) · [F 文件传输](#F) · [A 音频](#A) · [S 通用与维护](#S) · [组件与样式组](#styles)

<a id="E"></a>

## M0 · E 入口与窗口

| 编号与基线 | macOS | Windows | 目标与主组件 | 原型与迁移核对重点 |
|---|---|---|---|---|
| [E01 呼出与收起](UI_INVENTORY.md#E01) | 点击菜单栏图标，点外部收起 [MenuBarController 224](../../macos/Sources/App/MenuBarController.swift#L224) | 托盘左键或键盘激活，双击去重 [TrayIcon 568](../../windows/TrayIcon.cpp#L568) | 快捷面板外壳 · [Shell-02](COMPONENTS.md#Shell-02) | [演](p0-evidence/app.js.txt#L51) 菜单条代替系统图标，补键盘激活、双击去重与外点收起 |
| [E02 右键菜单](UI_INVENTORY.md#E02) | 右键或 Control 点按，与主面板原位切换 [MenuBarController 242](../../macos/Sources/App/MenuBarController.swift#L242) | 右键菜单及原生菜单路径 [TrayIcon 593](../../windows/TrayIcon.cpp#L593) | 右键菜单 · [Shell-04](COMPONENTS.md#Shell-04) | [差](p0-evidence/app.js.txt#L223) 右键缺恢复跨屏和校准完成，按会话切换动作 |
| [E03 常驻状态](UI_INVENTORY.md#E03) | 图标及提示反映传输、暂停、跨屏与锁定 [MenuBarController 128](../../macos/Sources/App/MenuBarController.swift#L128) | 图标反映在线、传输和跨屏，箭头闪烁 [TrayIcon 287](../../windows/TrayIcon.cpp#L287) | 系统图标 · [Shell-01](COMPONENTS.md#Shell-01) | [缺](p0-evidence/app.js.txt#L51) 固定图标，补在线、传输、暂停和锁定状态 |
| [E04 独立主窗口与应用菜单](UI_INVENTORY.md#E04) | Dock 重开、显示主窗口、编辑、窗口、关于等命令 [MonitorSwitchApp 101](../../macos/Sources/App/MonitorSwitchApp.swift#L101) | — | 主窗口、系统菜单 · [Shell-05](COMPONENTS.md#Shell-05) | [原](p0-evidence/app.js.txt#L51) 顶部按钮不覆盖 Dock 重开及应用菜单 |
| [E05 主面板头部](UI_INVENTORY.md#E05) | 当前屏、数量、连接信息、测速刷新、设置 [PanelContent 207](../../macos/Sources/App/PanelContent.swift#L207) | 标题、连接摘要、测速刷新、设置 [MainWindow 584](../../windows/MainWindow.cpp#L584) | 面板公共顶栏 · [Shell-03](COMPONENTS.md#Shell-03) | [差](p0-evidence/app.js.txt#L200) 仅标题、刷新和设置，补当前设备、连接摘要与探测结果 |
| [E06 无外接屏](UI_INVENTORY.md#E06) | 显示设置、权限引导入口 [PanelContent 1040](../../macos/Sources/App/PanelContent.swift#L1040) | 空态卡、打开设置 [MainWindow 662](../../windows/MainWindow.cpp#L662) | 快屏、显示 · [Shell-03](COMPONENTS.md#Shell-03) | [缺](p0-evidence/app.js.txt#L115) 固定三屏，补无外屏、全离线及权限恢复 |
| [E07 面板模块开关](UI_INVENTORY.md#E07) | 画面与控光、音频路由、屏幕开关、显示拓扑 [MenuBarController 761](../../macos/Sources/App/MenuBarController.swift#L761) | 画面与控光、物理屏幕对应、音频路由 [ContextMenuWindow 374](../../windows/ContextMenuWindow.cpp#L374) | 右键菜单、外观与主题 · [Shell-04](COMPONENTS.md#Shell-04) | [差](p0-evidence/app.js.txt#L221) Windows 复用屏幕开关文案，按实际物理屏对应能力分流 |
| [E08 设置导航](UI_INVENTORY.md#E08) | 四页签，按指定页打开 [SettingsView 5](../../macos/Sources/App/SettingsView.swift#L5) | 四页签，支持协同与音频直达 [SettingsWindow 637](../../windows/SettingsWindow.cpp#L637) | 控制中心侧栏 · [Shell-05](COMPONENTS.md#Shell-05) | [差](p0-evidence/app.js.txt#L198) 12 个页键加分段，补全 15 个可寻址目标和来源 |
| [E09 面板尺寸与定位](UI_INVENTORY.md#E09) | 按可用高度滚动，弹窗跟随菜单栏 [MenuBarController 606](../../macos/Sources/App/MenuBarController.swift#L606) | 高度上限、缩放与锚点定位 [MainWindow 4141](../../windows/MainWindow.cpp#L4141) | 面板外壳 · [Shell-02](COMPONENTS.md#Shell-02) | [原](p0-evidence/app.js.txt#L199) 需验证真实工作区边界、锚点和混合 DPI |
| [E10 退出和恢复](UI_INVENTORY.md#E10) | 退出前恢复屏幕与色彩曲线 [MonitorSwitchApp 53](../../macos/Sources/App/MonitorSwitchApp.swift#L53) | 退出命令和托盘宿主清理，另有崩溃恢复路径 [TrayHost 167](../../windows/TrayHost.cpp#L167) | 右键菜单、面板尾部 · [Shell-04](COMPONENTS.md#Shell-04) | [差](p0-evidence/app.js.txt#L362) 退出直接改模拟电源，验证软关闭与色彩曲线实际恢复 |

<a id="D"></a>

## M1 · D 屏幕控制与连接

| 编号与基线 | macOS | Windows | 目标与主组件 | 原型与迁移核对重点 |
|---|---|---|---|---|
| [D01 选择显示器](UI_INVENTORY.md#D01) | 智能屏、普通外接屏与内置屏分支 [PanelContent 296](../../macos/Sources/App/PanelContent.swift#L296) | 外接屏切换，内置亮度独立显示 [MainWindow 2098](../../windows/MainWindow.cpp#L2098) | 快屏、显示 · [Display-01](COMPONENTS.md#Display-01) | [演](p0-evidence/app.js.txt#L118) 三个固定下标改为稳定屏幕身份，保留系统能力分支 |
| [D02 内置屏亮度](UI_INVENTORY.md#D02) | 原生亮度滑块 [PanelContent 1865](../../macos/Sources/App/PanelContent.swift#L1865) | WMI 亮度卡，设置列表内置行只读 [MainWindow 384](../../windows/MainWindow.cpp#L384) | 快屏 · [Display-02](COMPONENTS.md#Display-02) | [演](p0-evidence/app.js.txt#L120) 用内置样例替代原生亮度与 WMI，复核 Windows 只读列表 |
| [D03 外接亮度与背光](UI_INVENTORY.md#D03) | 智能屏背光及普通屏硬件或软件亮度 [PanelContent 1215](../../macos/Sources/App/PanelContent.swift#L1215) | 按控制通道显示背光、亮度与软件标记 [MainWindow 2054](../../windows/MainWindow.cpp#L2054) | 快屏、显示 · [Display-02](COMPONENTS.md#Display-02) | [差](p0-evidence/app.js.txt#L252) 数值立即生效，补通道、失败、拔屏及迟到回报 |
| [D04 对比度](UI_INVENTORY.md#D04) | 支持的普通外接屏 [PanelContent 2254](../../macos/Sources/App/PanelContent.swift#L2254) | 按能力显示硬件对比度 [MainWindow 2120](../../windows/MainWindow.cpp#L2120) | 快屏、显示 · [Display-02](COMPONENTS.md#Display-02) | [演](p0-evidence/app.js.txt#L122) 仅竖屏样例，按真实能力显隐 |
| [D05 显示器音量与静音](UI_INVENTORY.md#D05) | 混音器可见时隐藏传统音量 [PanelContent 109](../../macos/Sources/App/PanelContent.swift#L109) | 同时依赖设备能力和音频卡显隐 [MainWindow 2077](../../windows/MainWindow.cpp#L2077) | 快屏、快音 · [Display-02](COMPONENTS.md#Display-02) | [差](p0-evidence/app.js.txt#L121) 隐藏音频卡后外屏一律显示硬件音量，补能力校验 |
| [D06 画面与精密控光](UI_INVENTORY.md#D06) | 智能屏展开画面模式、HDR 提示与控光 [PanelContent 1370](../../macos/Sources/App/PanelContent.swift#L1370) | 标准、游戏、电影及关低中高控光，HDR 标识 [MainWindow 1513](../../windows/MainWindow.cpp#L1513) | 快屏、显示 · [Display-03](COMPONENTS.md#Display-03) | [演](p0-evidence/app.js.txt#L123) 保留模式与控光，补 HDR 限制和写入失败 |
| [D07 智能屏切源](UI_INVENTORY.md#D07) | 输入口、当前源、切换中、主机标记 [PanelContent 1649](../../macos/Sources/App/PanelContent.swift#L1649) | 信号源按钮、当前源、已连接主机提示 [MainWindow 3301](../../windows/MainWindow.cpp#L3301) | 快屏 · [Display-04](COMPONENTS.md#Display-04) | [差](p0-evidence/app.js.txt#L308) 按连接状态推断切换风险，需有目标主机和切换中状态 |
| [D08 多屏同步切源](UI_INVENTORY.md#D08) | 多屏同步开关与在线目标判断 [PanelContent 1179](../../macos/Sources/App/PanelContent.swift#L1179) | 同步切源胶囊及状态 [MainWindow 3202](../../windows/MainWindow.cpp#L3202) | 快屏 · [Display-04](COMPONENTS.md#Display-04) | [差](p0-evidence/app.js.txt#L309) 固定写两个外屏，改按在线目标逐屏回报 |
| [D09 普通屏切源](UI_INVENTORY.md#D09) | 本机锚定端口、单向切换提示、对端匹配 [PanelContent 2078](../../macos/Sources/App/PanelContent.swift#L2078) | 按 DDC 能力显示端口与中继 [MainWindow 3464](../../windows/MainWindow.cpp#L3464) | 快屏、设备 · [Display-04](COMPONENTS.md#Display-04) | [差](p0-evidence/app.js.txt#L119) 固定 HDMI 1 为本机，改读锚定口和中继可用性 |
| [D10 屏幕软断开与恢复](UI_INVENTORY.md#D10) | 按屏开关、至少留一屏、全部开启 [PanelContent 412](../../macos/Sources/App/PanelContent.swift#L412) | 物理屏幕列表与选中屏软断开快捷操作 [MainWindow 2160](../../windows/MainWindow.cpp#L2160) | 快屏、显示 · [Display-05](COMPONENTS.md#Display-05) | [演](p0-evidence/app.js.txt#L311) 已防关闭最后一屏，补全部开启与恢复失败 |
| [D11 显示拓扑重建](UI_INVENTORY.md#D11) | 探测、外接屏未就绪、重建进度和结果 [PanelContent 523](../../macos/Sources/App/PanelContent.swift#L523) | — | 快屏、显示 · [Display-05](COMPONENTS.md#Display-05) | [演](p0-evidence/app.js.txt#L360) 仅提示重建结果，补探测、进行中与防重复 |
| [D12 屏幕保护与恢复](UI_INVENTORY.md#D12) | 启动恢复、拔线后防全黑、合盖条件 [AppState 1679](../../macos/Sources/App/AppState.swift#L1679) | 托盘宿主异常清理 [TrayHost 167](../../windows/TrayHost.cpp#L167) | 屏幕状态、应用生命周期 · [Display-05](COMPONENTS.md#Display-05) | [原](p0-evidence/app.js.txt#L362) 真机验证合盖、热拔插、异常退出后的防全黑 |
| [D13 物理屏对应关系](UI_INVENTORY.md#D13) | 符合条件时互换两台屏幕对应 [PanelContent 394](../../macos/Sources/App/PanelContent.swift#L394) | 物理屏幕卡互换对应 [MainWindow 1680](../../windows/MainWindow.cpp#L1680) | 显示、快屏 · [Display-06](COMPONENTS.md#Display-06) | [缺](p0-evidence/app.js.txt#L124) 屏幕开关不能代替两台物理屏对应互换 |
| [D14 屏幕目录与详情](UI_INVENTORY.md#D14) | 主屏、内置、随航或虚拟、外接、历史配置 [SettingsView 546](../../macos/Sources/App/SettingsView.swift#L546) | 内置只读、外接、异机占用、离线配置 [SettingsWindow 2182](../../windows/SettingsWindow.cpp#L2182) | 显示、排列 · [Display-01](COMPONENTS.md#Display-01) | [差](p0-evidence/app.js.txt#L118) 仅在线或软断开，补历史、虚拟及占用分类 |
| [D15 命名与离线配置](UI_INVENTORY.md#D15) | 命名、未连接详情、重连、删除确认 [SettingsView 1361](../../macos/Sources/App/SettingsView.swift#L1361) | 命名、手动添加与删除配置 [SettingsWindow 3114](../../windows/SettingsWindow.cpp#L3114) | 显示 · [Display-06](COMPONENTS.md#Display-06) | [缺](p0-evidence/app.js.txt#L115) 缺命名、删除确认与离线配置编辑 |
| [D16 局域网扫描](UI_INVENTORY.md#D16) | 扫描无线 ADB 屏，待分配 IP 池 [SettingsView 492](../../macos/Sources/App/SettingsView.swift#L492) | 扫描 IP、待分配池、手动添加 [SettingsWindow 2831](../../windows/SettingsWindow.cpp#L2831) | 显示 / 无线显示器 · [Display-07](COMPONENTS.md#Display-07) | [演](p0-evidence/app.js.txt#L127) 扫描为提示，补待分配地址池和手动添加 |
| [D17 绑定与解绑](UI_INVENTORY.md#D17) | 拖放绑定、转移或互换、解绑 [SettingsView 737](../../macos/Sources/App/SettingsView.swift#L737) | 点击或拖放、转移或互换、解绑 [SettingsWindow 4695](../../windows/SettingsWindow.cpp#L4695) | 显示 / 无线显示器 · [Display-06](COMPONENTS.md#Display-06) | [缺](p0-evidence/app.js.txt#L127) 缺绑定、转移、互换和解绑 |
| [D18 无线 ADB](UI_INVENTORY.md#D18) | 启用、地址、连接测试、本地网络权限、重启重试 [SettingsView 936](../../macos/Sources/App/SettingsView.swift#L936) | 启用、地址与可选端口、连接测速 [SettingsWindow 3243](../../windows/SettingsWindow.cpp#L3243) | 显示 / 连接 · [Display-07](COMPONENTS.md#Display-07) | [演](p0-evidence/app.js.txt#L127) 固定地址与开关，补地址校验、连接测试及失败重试 |
| [D19 蓝牙自动部署](UI_INVENTORY.md#D19) | 通过 ADB 一键配置与进度 [SettingsView 1213](../../macos/Sources/App/SettingsView.swift#L1213) | 部署、失败重试、成功提示 [SettingsWindow 4938](../../windows/SettingsWindow.cpp#L4938) | 显示 / 蓝牙 · [Display-08](COMPONENTS.md#Display-08) | [缺](p0-evidence/app.js.txt#L127) 缺部署向导、进度与失败重试 |
| [D20 蓝牙手动配对](UI_INVENTORY.md#D20) | 扫描或停止、设备 ID、Token、保存 [SettingsView 1085](../../macos/Sources/App/SettingsView.swift#L1085) | 高级扫描、短 ID、地址、凭据、保存 [SettingsWindow 3619](../../windows/SettingsWindow.cpp#L3619) | 显示 / 蓝牙 · [Display-08](COMPONENTS.md#Display-08) | [差](p0-evidence/app.js.txt#L127) 布尔开关不能代替扫描、凭据和保存 |
| [D21 连接状态与修复](UI_INVENTORY.md#D21) | 蓝牙、Wi-Fi、鉴权失败、ADB 同步修复 [PanelContent 1500](../../macos/Sources/App/PanelContent.swift#L1500) | 连接状态、面板修复横幅及进度 [MainWindow 3040](../../windows/MainWindow.cpp#L3040) | 快屏、显示 / 连接 · [Display-08](COMPONENTS.md#Display-08) | [缺](p0-evidence/app.js.txt#L127) 补鉴权失败与同步修复，避免重复部署 |
| [D22 外部链接配置](UI_INVENTORY.md#D22) | midisplay 与旧 monitorswitch 协议，目标确认与取消 [AppState 2681](../../macos/Sources/App/AppState.swift#L2681) | — | 独立确认框 → 显示 · [Display-08](COMPONENTS.md#Display-08) | [原](p0-evidence/app.js.txt#L127) Mac 外部链接须保留目标确认、拒绝和旧协议兼容 |
| [D23 硬件能力检测](UI_INVENTORY.md#D23) | 重新探测、原生或盲写亮度、能力清单 [ExternalDisplaySettingsDetailView 185](../../macos/Sources/App/ExternalDisplaySettingsDetailView.swift#L185) | 重探 DDC 与当前通道标识 [SettingsWindow 3860](../../windows/SettingsWindow.cpp#L3860) | 显示 / 高级 · [Display-09](COMPONENTS.md#Display-09) | [演](p0-evidence/app.js.txt#L128) 重探仅提示，补盲写、能力列表和实际通道 |
| [D24 软件调光](UI_INVENTORY.md#D24) | Gamma、强制 Alpha 遮罩与触发原因 [ExternalDisplaySettingsDetailView 259](../../macos/Sources/App/ExternalDisplaySettingsDetailView.swift#L259) | 强制软件调光、Alpha 遮罩及 HDR 标识 [SettingsWindow 3892](../../windows/SettingsWindow.cpp#L3892) | 显示 / 高级、快屏 · [Display-09](COMPONENTS.md#Display-09) | [差](p0-evidence/app.js.txt#L122) 遮罩开关缺 Gamma、HDR 限制及原因说明 |
| [D25 自定义输入端口](UI_INVENTORY.md#D25) | 命名、添加、移除、还原默认、端口预设 [ExternalDisplaySettingsDetailView 476](../../macos/Sources/App/ExternalDisplaySettingsDetailView.swift#L476) | 自定义名称、16 位值及专有端口 [SettingsWindow 4107](../../windows/SettingsWindow.cpp#L4107) | 显示 / 信号源 · [Display-10](COMPONENTS.md#Display-10) | [缺](p0-evidence/app.js.txt#L128) 补编码、名称、增删与还原 |
| [D26 安全端口学习](UI_INVENTORY.md#D26) | 排除锚定口、试切、确认并保存 [ExternalDisplaySettingsDetailView 604](../../macos/Sources/App/ExternalDisplaySettingsDetailView.swift#L604) | 候选端口、单机风险确认、测试与加入 [SettingsWindow 4294](../../windows/SettingsWindow.cpp#L4294) | 显示 / 信号源 · [Display-10](COMPONENTS.md#Display-10) | [差](p0-evidence/app.js.txt#L359) 试切复用同步命令，限定单屏并分开测试与保存 |
| [D27 兼容性报告](UI_INVENTORY.md#D27) | 复制脱敏报告，通用页亦有入口 [ExternalDisplaySettingsDetailView 769](../../macos/Sources/App/ExternalDisplaySettingsDetailView.swift#L769) | 复制及导出 Markdown [SettingsWindow 4578](../../windows/SettingsWindow.cpp#L4578) | 显示 / 高级、诊断 · [Display-11](COMPONENTS.md#Display-11) | [差](p0-evidence/app.js.txt#L356) 全局模拟报告，补目标屏、脱敏复制及 Windows 导出 |

<a id="L"></a>

## M2 · L 排列与实屏校准

| 编号与基线 | macOS | Windows | 目标与主组件 | 原型与迁移核对重点 |
|---|---|---|---|---|
| [L01 等比画布](UI_INVENTORY.md#L01) | 显示器与排列页复用统一画布组件 [PeerSettingsView 617](../../macos/Sources/App/PeerSettingsView.swift#L617) | 显示器页显示本机与协同主机画布 [SettingsWindow 1871](../../windows/SettingsWindow.cpp#L1871) | 排列 · [Layout-01](COMPONENTS.md#Layout-01) | [差](p0-evidence/app.js.txt#L132) 百分比布局替代毫米投影，按实际尺寸与方向重建 |
| [L02 拖动粗排](UI_INVENTORY.md#L02) | 毫米坐标、吸附、松手消除重叠 [PeerSettingsView 801](../../macos/Sources/App/PeerSettingsView.swift#L801) | 磁吸、消重叠、提交布局 [SettingsWindow 8615](../../windows/SettingsWindow.cpp#L8615) | 排列 · [Layout-01](COMPONENTS.md#Layout-01) | [演](p0-evidence/app.js.txt#L388) 有拖动和碰撞回退，补跨机吸附、松手提交与拒绝恢复 |
| [L03 物理尺寸修正](UI_INVENTORY.md#L03) | 输入对角线英寸、应用、还原 EDID [ExternalDisplaySettingsDetailView 379](../../macos/Sources/App/ExternalDisplaySettingsDetailView.swift#L379) | 估算、手动锁定、恢复 EDID [SettingsWindow 3976](../../windows/SettingsWindow.cpp#L3976) | 显示 / 尺寸、排列 · [Layout-02](COMPONENTS.md#Layout-02) | [演](p0-evidence/app.js.txt#L322) 缺解除手动锁定与恢复 EDID |
| [L04 按物理尺寸跨屏](UI_INVENTORY.md#L04) | 开关，PPI 差值推荐 [SettingsView 380](../../macos/Sources/App/SettingsView.swift#L380) | 本机接缝重映射开关 [SettingsWindow 2038](../../windows/SettingsWindow.cpp#L2038) | 排列 · [Layout-02](COMPONENTS.md#Layout-02) | [演](p0-evidence/app.js.txt#L134) 仅布尔偏好，核对实际接缝位置和 PPI 推荐 |
| [L05 屏幕识别](UI_INVENTORY.md#L05) | 全部识别和指定屏识别 [SettingsView 432](../../macos/Sources/App/SettingsView.swift#L432) | 全部、单屏及面板识别 [MainWindow 1722](../../windows/MainWindow.cpp#L1722) | 排列、显示 → 识别卡 · [Layout-03](COMPONENTS.md#Layout-03) | [演](p0-evidence/app.js.txt#L229) 浏览器视口显示编号，补各物理屏覆盖与穿透 |
| [L06 校准入口](UI_INVENTORY.md#L06) | 画布、右键及面板底部校准入口 [PanelContent 1004](../../macos/Sources/App/PanelContent.swift#L1004) | 画布、物理屏卡、右键菜单 [ContextMenuWindow 999](../../windows/ContextMenuWindow.cpp#L999) | 排列、快屏、右键菜单 · [Layout-04](COMPONENTS.md#Layout-04) | [差](p0-evidence/app.js.txt#L203) 有排列跳转，保留面板、画布与右键直接校准 |
| [L07 实屏标尺](UI_INVENTORY.md#L07) | 辅助线、接缝滑块、完成按钮 [ScreenCalibrationOverlay 1190](../../macos/Sources/App/ScreenCalibrationOverlay.swift#L1190) | 实屏毫米标尺、辅助线与完成 [ScreenCalibrationOverlay 2363](../../windows/ScreenCalibrationOverlay.cpp#L2363) | 实屏校准层 · [Layout-05](COMPONENTS.md#Layout-05) | [演](p0-evidence/app.js.txt#L261) 单一接缝偏移，补多接缝、缩放及命中边界 |
| [L08 校准退出与中断](UI_INVENTORY.md#L08) | 单 Esc 退出、放弃未松手草稿、已提交结果保留 [ScreenCalibrationController 258](../../macos/Sources/App/ScreenCalibrationController.swift#L258) | 校准时优先截获单 Esc [SoftKvmEngine 4719](../../windows/SoftKvmEngine.cpp#L4719) | 实屏校准层 · [Layout-05](COMPONENTS.md#Layout-05) | [演](p0-evidence/app.js.txt#L412) Esc 草稿回退可演示，补断链、拔屏和光标恢复 |
| [L09 协同页返回排列](UI_INVENTORY.md#L09) | 前往排列快捷行 [PeerSettingsView 548](../../macos/Sources/App/PeerSettingsView.swift#L548) | 前往排列 [SettingsWindow 7752](../../windows/SettingsWindow.cpp#L7752) | 设备 → 排列 · [Layout-04](COMPONENTS.md#Layout-04) | [演](p0-evidence/app.js.txt#L140) 已有排列跳转，复核返回目标与选中屏 |

<a id="N"></a>

## M3 · N 多机连接与共享屏

| 编号与基线 | macOS | Windows | 目标与主组件 | 原型与迁移核对重点 |
|---|---|---|---|---|
| [N01 发现与手动连接](UI_INVENTORY.md#N01) | 扫描附近设备、选择或输入 IP [PeerSettingsView 285](../../macos/Sources/App/PeerSettingsView.swift#L285) | 扫描、手动 IPv4 或 IPv6、无效地址提示 [SettingsWindow 7428](../../windows/SettingsWindow.cpp#L7428) | 设备 · [Peer-01](COMPONENTS.md#Peer-01) | [差](p0-evidence/app.js.txt#L367) 只接受 IPv4，Windows 保留 IPv6 与格式错误提示 |
| [N02 接收连接请求](UI_INVENTORY.md#N02) | 协同页待确认横幅、允许或拒绝 [PeerSettingsView 49](../../macos/Sources/App/PeerSettingsView.swift#L49) | 协同页请求卡、允许或拒绝 [SettingsWindow 7240](../../windows/SettingsWindow.cpp#L7240) | 设备 / 连接请求 · [Peer-02](COMPONENTS.md#Peer-02) | [演](p0-evidence/app.js.txt#L329) 模拟允许与拒绝，补过期请求和快协提示 |
| [N03 当前连接](UI_INVENTORY.md#N03) | 主机、链路、回报率、重连与断开 [PeerSettingsView 200](../../macos/Sources/App/PeerSettingsView.swift#L200) | 有线或无线、地址、回报率、断开及高延迟建议 [SettingsWindow 7307](../../windows/SettingsWindow.cpp#L7307) | 快协、设备 · [Peer-02](COMPONENTS.md#Peer-02) | [差](p0-evidence/app.js.txt#L325) 连接布尔翻转，明确当前配对、对端通知与本地槽位 |
| [N04 信任记录](UI_INVENTORY.md#N04) | 当前设备过滤、已信任设备切换和移除 [PeerSettingsView 449](../../macos/Sources/App/PeerSettingsView.swift#L449) | 当前槽位、切换连接、移除 [SettingsWindow 7630](../../windows/SettingsWindow.cpp#L7630) | 设备 / 已信任 · [Peer-02](COMPONENTS.md#Peer-02) | [差](p0-evidence/app.js.txt#L326) 移除后仍可直接连回，应走新请求与授权 |
| [N05 自动重连与链路回退](UI_INVENTORY.md#N05) | 有线中断后尝试无线等路径 [PeerLinkController 1772](../../macos/Sources/App/PeerLinkController.swift#L1772) | 连接监督与自动重连 [PeerLink 2498](../../windows/PeerLink.cpp#L2498) | 设备、快协状态 · [Peer-02](COMPONENTS.md#Peer-02) | [原](p0-evidence/app.js.txt#L325) 缺有线失效、无线回退与自动重连状态 |
| [N06 共享屏接力切回](UI_INVENTORY.md#N06) | 共享显示器卡，双机接力切回入口 [PeerSettingsView 572](../../macos/Sources/App/PeerSettingsView.swift#L572) | 协同页切回与 DDC 中继按钮 [MainWindow 3606](../../windows/MainWindow.cpp#L3606) | 快屏、设备 / 共享显示器 · [Peer-03](COMPONENTS.md#Peer-03) | [演](p0-evidence/app.js.txt#L310) 固定第二屏，按目标主机与中继回报切回 |
| [N07 异机占用避让](UI_INVENTORY.md#N07) | 异机占用后的断开策略 [AppState 1880](../../macos/Sources/App/AppState.swift#L1880) | 临时断开状态与切回恢复 [SettingsWindow 3212](../../windows/SettingsWindow.cpp#L3212) | 显示、排列、设备 · [Peer-03](COMPONENTS.md#Peer-03) | [缺](p0-evidence/app.js.txt#L140) 补异机占用、避让解释与切回恢复 |
| [N08 防火墙配置](UI_INVENTORY.md#N08) | — | 协同端口放行、处理中、已放行 [SettingsWindow 7831](../../windows/SettingsWindow.cpp#L7831) | 设备 / 连接诊断 · [Peer-01](COMPONENTS.md#Peer-01) | [差](p0-evidence/app.js.txt#L351) 防火墙与权限页状态分离，应复用一份实际回报 |

<a id="K"></a>

## M4 · K 键鼠共享

| 编号与基线 | macOS | Windows | 目标与主组件 | 原型与迁移核对重点 |
|---|---|---|---|---|
| [K01 跨屏会话控制](UI_INVENTORY.md#K01) | 右键等待、恢复跨屏、锁定或解锁 [MenuBarController 835](../../macos/Sources/App/MenuBarController.swift#L835) | 右键开启或关闭跨屏，活动时可锁定或解锁 [ContextMenuWindow 1033](../../windows/ContextMenuWindow.cpp#L1033) | 快协、右键菜单、键鼠 · [Peer-04](COMPONENTS.md#Peer-04) | [差](p0-evidence/app.js.txt#L328) 锁定强制开启跨屏，恢复、锁定和启用应独立 |
| [K02 快捷键录制](UI_INVENTORY.md#K02) | 默认 Control + Command + K，可录制、取消、恢复 [PeerSettingsView 1290](../../macos/Sources/App/PeerSettingsView.swift#L1290) | 默认 Ctrl + Alt + K，录制与冲突检查 [SettingsWindow 7962](../../windows/SettingsWindow.cpp#L7962) | 键鼠、快捷键 · [Peer-05](COMPONENTS.md#Peer-05) | [演](p0-evidence/app.js.txt#L447) 可录制，补注册失败和冲突时保留旧绑定 |
| [K03 共享输入与边缘穿越](UI_INVENTORY.md#K03) | 根据焦点与锁定状态处理穿越、返回及按键 [SoftKvmController 799](../../macos/Sources/App/SoftKvmController.swift#L799) | 跨屏、双端鼠标与键盘事件处理 [SoftKvmEngine 5726](../../windows/SoftKvmEngine.cpp#L5726) | 跨屏输入、快协状态 · [Peer-04](COMPONENTS.md#Peer-04) | [原](p0-evidence/app.js.txt#L455) 页面按键无法验证键鼠转发、焦点穿越和释放 |
| [K04 按键映射说明](UI_INVENTORY.md#K04) | 同构直通或跨系统映射只读说明 [PeerSettingsView 1186](../../macos/Sources/App/PeerSettingsView.swift#L1186) | 静态 Option → Win、Cmd → Alt 说明 [SettingsWindow 8069](../../windows/SettingsWindow.cpp#L8069) | 键鼠 · [Peer-05](COMPONENTS.md#Peer-05) | [差](p0-evidence/app.js.txt#L148) 固定异构映射，按实际主机组合展示 |
| [K05 切源跟随焦点](UI_INVENTORY.md#K05) | 切源自动跟随焦点开关 [PeerSettingsView 1179](../../macos/Sources/App/PeerSettingsView.swift#L1179) | 相同选项 [SettingsWindow 8075](../../windows/SettingsWindow.cpp#L8075) | 键鼠、共享显示器 · [Peer-05](COMPONENTS.md#Peer-05) | [演](p0-evidence/app.js.txt#L148) 有开关，验证与同步切源互不混用 |
| [K06 权限与高权限输入](UI_INVENTORY.md#K06) | 辅助功能授权提示与跳转 [PeerSettingsView 1159](../../macos/Sources/App/PeerSettingsView.swift#L1159) | 系统输入服务启用、禁用、更新与高权限拦截提示 [SettingsWindow 8113](../../windows/SettingsWindow.cpp#L8113) | 键鼠、系统权限 · [Peer-06](COMPONENTS.md#Peer-06) | [差](p0-evidence/app.js.txt#L148) 本地模拟开关替代系统授权或服务，补重检和拒绝 |
| [K07 紧急收回](UI_INVENTORY.md#K07) | 三次 Esc 收回后可用主快捷键恢复 [SoftKvmController 1774](../../macos/Sources/App/SoftKvmController.swift#L1774) | 三次 Esc 紧急释放与通知 [SoftKvmEngine 4755](../../windows/SoftKvmEngine.cpp#L4755) | 全局输入、状态提示 · [Peer-04](COMPONENTS.md#Peer-04) | [演](p0-evidence/app.js.txt#L440) 可演示三击，需真机核对全局拦截、按键释放和再入 |
| [K08 跨屏视觉反馈](UI_INVENTORY.md#K08) | 近边辉光、文件拖拽随行徽标 [CursorPortalOverlay 755](../../macos/Sources/App/CursorPortalOverlay.swift#L755) | 边缘与提示浮层 [CursorPortalOverlay 21](../../windows/CursorPortalOverlay.cpp#L21) | 光标与边缘提示 · [Peer-07](COMPONENTS.md#Peer-07) | [演](p0-evidence/app.js.txt#L315) 边缘提示未绑定真实拖放，补随行徽标和清理 |

<a id="C"></a>

## M5 · C 剪贴板

| 编号与基线 | macOS | Windows | 目标与主组件 | 原型与迁移核对重点 |
|---|---|---|---|---|
| [C01 共用开关](UI_INVENTORY.md#C01) | 剪贴板共用与文件拖拽同一开关 [PeerSettingsView 1197](../../macos/Sources/App/PeerSettingsView.swift#L1197) | 剪贴板与文件共享同一开关 [SettingsWindow 8216](../../windows/SettingsWindow.cpp#L8216) | 快协、剪贴板、文件 · [File-01](COMPONENTS.md#File-01) | [演](p0-evidence/app.js.txt#L150) 两页共享同一标志，核验关闭时索引与任务策略 |
| [C02 文字与图片](UI_INVENTORY.md#C02) | 文件优先，其次 PNG 或 TIFF，再取纯文本，防回环 [ClipboardSyncController 699](../../macos/Sources/App/ClipboardSyncController.swift#L699) | PNG、位图转换、Unicode 文本 [ClipboardAndFileSync 2390](../../windows/ClipboardAndFileSync.cpp#L2390) | 剪贴板 · [File-01](COMPONENTS.md#File-01) | [原](p0-evidence/app.js.txt#L150) 说明文字不覆盖文件优先级、图片转换与防回环 |
| [C03 文件与文件夹索引](UI_INVENTORY.md#C03) | 先同步待粘贴索引，Cmd + V 触发接收 [ClipboardSyncController 775](../../macos/Sources/App/ClipboardSyncController.swift#L775) | 待粘贴提示、Ctrl + V 触发 [MainWindow 2638](../../windows/MainWindow.cpp#L2638) | 快协、剪贴板 → 文件 · [File-02](COMPONENTS.md#File-02) | [演](p0-evidence/app.js.txt#L149) 固定待粘贴样例，核对仅索引及真实粘贴触发 |
| [C04 待粘贴操作](UI_INVENTORY.md#C04) | 数量、清除索引、粘贴至默认目录 [PanelContent 625](../../macos/Sources/App/PanelContent.swift#L625) | 待粘贴横幅、粘贴至默认目录 [MainWindow 2685](../../windows/MainWindow.cpp#L2685) | 快协、文件 · [File-02](COMPONENTS.md#File-02) | [演](p0-evidence/app.js.txt#L333) 清索引和默认粘贴分开，验证清除不收文件 |

<a id="F"></a>

## M5 · F 文件传输

| 编号与基线 | macOS | Windows | 目标与主组件 | 原型与迁移核对重点 |
|---|---|---|---|---|
| [F01 接收目录](UI_INVENTORY.md#F01) | 选择文件夹、在访达打开 [PeerSettingsView 1204](../../macos/Sources/App/PeerSettingsView.swift#L1204) | 选择目录、打开资源管理器 [SettingsWindow 8238](../../windows/SettingsWindow.cpp#L8238) | 文件 / 接收位置 · [File-03](COMPONENTS.md#File-03) | [差](p0-evidence/app.js.txt#L341) 循环示例目录，改用系统选取、取消与定位 |
| [F02 落点解析与回退](UI_INVENTORY.md#F02) | 访达、桌面、非访达应用，自动化权限不足时回退 [ClipboardSyncController 910](../../macos/Sources/App/ClipboardSyncController.swift#L910) | 未识别落点时提示存至默认目录 [MainWindow 2785](../../windows/MainWindow.cpp#L2785) | 文件、完成提示 · [File-03](COMPONENTS.md#File-03) | [原](p0-evidence/app.js.txt#L152) 补真实落点、权限不足与回退位置 |
| [F03 跨机拖拽](UI_INVENTORY.md#F03) | 双向拖拽会话与普通剪贴板隔离 [ClipboardSyncController 175](../../macos/Sources/App/ClipboardSyncController.swift#L175) | 拖动会话监控与文件同步 [WinDragSessionMonitor 941](../../windows/WinDragSessionMonitor.cpp#L941) | 拖拽反馈 → 文件 · [File-04](COMPONENTS.md#File-04) | [原](p0-evidence/app.js.txt#L151) 新建任务不能代表跨机拖拽会话与取消 |
| [F04 并行任务列表](UI_INVENTORY.md#F04) | 主面板逐项显示发送与接收进度 [PanelContent 675](../../macos/Sources/App/PanelContent.swift#L675) | 任务汇总、计算大小、传输与暂停 [MainWindow 2723](../../windows/MainWindow.cpp#L2723) | 快协、文件 / 当前任务 · [File-05](COMPONENTS.md#File-05) | [演](p0-evidence/app.js.txt#L103) 模拟进度与数量上限，补统计中和双向并发 |
| [F05 任务操作](UI_INVENTORY.md#F05) | 逐项暂停、继续、取消 [PanelContent 753](../../macos/Sources/App/PanelContent.swift#L753) | 逐项暂停、继续、取消 [MainWindow 2940](../../windows/MainWindow.cpp#L2940) | 快协、文件、传输浮窗 · [File-06](COMPONENTS.md#File-06) | [差](p0-evidence/app.js.txt#L337) 确认后立即移除，补取消中、终态和失败回报 |
| [F06 落盘与失败](UI_INVENTORY.md#F06) | 完成、失败与回退提示 [PanelContent 854](../../macos/Sources/App/PanelContent.swift#L854) | 同名处理、空间不足、校验失败和清理 [ClipboardAndFileSync 1347](../../windows/ClipboardAndFileSync.cpp#L1347) | 文件 / 结果 · [File-06](COMPONENTS.md#File-06) | [差](p0-evidence/app.js.txt#L114) 百分比直接标为已校验，补同名、空间与校验失败 |
| [F07 结果定位](UI_INVENTORY.md#F07) | 在访达中显示、关闭提示 [PanelContent 870](../../macos/Sources/App/PanelContent.swift#L870) | 打开定位或目录 [MainWindow 2996](../../windows/MainWindow.cpp#L2996) | 文件、传输浮窗 · [File-06](COMPONENTS.md#File-06) | [演](p0-evidence/app.js.txt#L340) 仅位置说明，核对实际文件与回退目录 |
| [F08 传输胶囊](UI_INVENTORY.md#F08) | 进度、逐项操作、溢出跳转 [TransferCapsuleView 70](../../macos/Sources/App/TransferCapsuleView.swift#L70) | 非激活浮窗、任务控制及溢出汇总 [TransferCapsuleHud 804](../../windows/TransferCapsuleHud.cpp#L804) | 传输浮窗 → 文件 · [File-07](COMPONENTS.md#File-07) | [差](p0-evidence/app.js.txt#L316) 无任务时演示浮窗会创建任务，原生显示不得发命令 |

<a id="A"></a>

## M6 · A 音频

| 编号与基线 | macOS | Windows | 目标与主组件 | 原型与迁移核对重点 |
|---|---|---|---|---|
| [A01 音频卡显隐](UI_INVENTORY.md#A01) | 右键及音频设置共用开关 [AudioSettingsPaneView 62](../../macos/Sources/App/AudioSettingsPaneView.swift#L62) | 右键及音频设置共用开关 [SettingsWindow 5443](../../windows/SettingsWindow.cpp#L5443) | 快音、输入输出、右键菜单 · [Audio-01](COMPONENTS.md#Audio-01) | [演](p0-evidence/app.js.txt#L169) 可重显，补与右键、偏好和 D05 同步的实机检查 |
| [A02 视图偏好](UI_INVENTORY.md#A02) | 托盘视图三选一，面板视图名跳设置 [AudioSettingsPaneView 29](../../macos/Sources/App/AudioSettingsPaneView.swift#L29) | 同三种视图与设置跳转 [SettingsWindow 5299](../../windows/SettingsWindow.cpp#L5299) | 路由 / 显示方式 · [Audio-02](COMPONENTS.md#Audio-02) | [差](p0-evidence/app.js.txt#L302) 视图可切但未持久化，补视图偏好与详情直达 |
| [A03 折叠摘要](UI_INVENTORY.md#A03) | 主音量、静音、活动输出、回声消除状态 [AudioMixerDeckView 460](../../macos/Sources/App/AudioMixerDeckView.swift#L460) | 主输出、静音、活跃数量、默认或无输出 [AudioMixerDeckControl 1437](../../windows/AudioMixerDeckControl.cpp#L1437) | 快音 · [Audio-01](COMPONENTS.md#Audio-01) | [演](p0-evidence/app.js.txt#L170) 有输出摘要，补活动数、空态与回声消除运行状态 |
| [A04 在线设备快捷列表](UI_INVENTORY.md#A04) | 麦克风和输出列表、使用中与未使用 [AudioMixerDeckView 513](../../macos/Sources/App/AudioMixerDeckView.swift#L513) | 在线输入与输出、空列表提示 [AudioMixerDeckControl 1659](../../windows/AudioMixerDeckControl.cpp#L1659) | 快音、输入输出 · [Audio-01](COMPONENTS.md#Audio-01) | [差](p0-evidence/app.js.txt#L347) 循环固定设备，补在线列表、占用与空态 |
| [A05 场景磁带](UI_INVENTORY.md#A05) | 翻面、编辑音源、断开与完成 [AudioRouterTapeView 72](../../macos/Sources/App/AudioRouterTapeView.swift#L72) | 磁带翻面、选择线路、断开全部与完成 [AudioMixerDeckControl 2547](../../windows/AudioMixerDeckControl.cpp#L2547) | 快音、路由 · [Audio-04](COMPONENTS.md#Audio-04) | [演](p0-evidence/app.js.txt#L161) 编辑线路可演示，补断开全部与完成回读 |
| [A06 触点矩阵](UI_INVENTORY.md#A06) | 行是输出、列是主机，交点接通或断开 [AudioRouterMatrixView 38](../../macos/Sources/App/AudioRouterMatrixView.swift#L38) | 矩阵、已接通但静音等状态 [AudioMixerDeckControl 2858](../../windows/AudioMixerDeckControl.cpp#L2858) | 快音、路由 · [Audio-05](COMPONENTS.md#Audio-05) | [演](p0-evidence/app.js.txt#L163) 固定矩阵，补已接通但静音及设备变动 |
| [A07 监听转盘](UI_INVENTORY.md#A07) | 切换聚焦设备、旋转调音、单击静音、微调 [AudioRouterDialView 45](../../macos/Sources/App/AudioRouterDialView.swift#L45) | 设备横移、转盘、正负 1% 和路由按钮 [AudioMixerDeckControl 3288](../../windows/AudioMixerDeckControl.cpp#L3288) | 快音、路由 · [Audio-06](COMPONENTS.md#Audio-06) | [演](p0-evidence/app.js.txt#L164) 可调旋钮，验证切换聚焦输出时的独立静音与读数 |
| [A08 主机音源](UI_INVENTORY.md#A08) | 逐主机调音、静音与接入输出 [AudioRouterTapeView 37](../../macos/Sources/App/AudioRouterTapeView.swift#L37) | 单击静音、横向拖动调音 [AudioMixerDeckControl 1862](../../windows/AudioMixerDeckControl.cpp#L1862) | 快音、路由 · [Audio-03](COMPONENTS.md#Audio-03) | [演](p0-evidence/app.js.txt#L406) 测过 3 与 4 像素，补回拖和捕获丢失 |
| [A09 输出设备与有效读数](UI_INVENTORY.md#A09) | 选择输出路径、有效输出读数与空态 [AudioMixerDeckView 1499](../../macos/Sources/App/AudioMixerDeckView.swift#L1499) | 输出端调音、有效读数与无输出 [AudioMixerDeckControl 4276](../../windows/AudioMixerDeckControl.cpp#L4276) | 快音、路由 · [Audio-03](COMPONENTS.md#Audio-03) | [差](p0-evidence/app.js.txt#L345) 选中音量不能代表实时有效输出，补无输出 |
| [A10 麦克风选择与增益](UI_INVENTORY.md#A10) | 选择输入、增益、静音、未检测到设备 [AudioMixerDeckView 1093](../../macos/Sources/App/AudioMixerDeckView.swift#L1093) | 当前输入、展开、拖动增益与静音 [AudioMixerDeckControl 3735](../../windows/AudioMixerDeckControl.cpp#L3735) | 快音、输入输出 · [Audio-07](COMPONENTS.md#Audio-07) | [演](p0-evidence/app.js.txt#L173) 可选输入、增益与静音，补无麦克风和设备失效 |
| [A11 分发麦克风](UI_INVENTORY.md#A11) | 按接收主机选择，显示未发送和发送目标 [AudioMixerDeckView 1343](../../macos/Sources/App/AudioMixerDeckView.swift#L1343) | 发送至主机的开关列表 [AudioMixerDeckControl 4216](../../windows/AudioMixerDeckControl.cpp#L4216) | 快音、路由 · [Audio-07](COMPONENTS.md#Audio-07) | [差](p0-evidence/app.js.txt#L343) 按下标选择接收方，必须绑定稳定主机身份 |
| [A12 自动回声消除](UI_INVENTORY.md#A12) | 开关及运行中提示 [AudioSettingsPaneView 92](../../macos/Sources/App/AudioSettingsPaneView.swift#L92) | 开关与实际启用提示 [SettingsWindow 5479](../../windows/SettingsWindow.cpp#L5479) | 输入输出、快音状态 · [Audio-08](COMPONENTS.md#Audio-08) | [差](p0-evidence/app.js.txt#L176) 开关缺实际运行条件和状态 |
| [A13 虚拟麦克风](UI_INVENTORY.md#A13) | 驱动检测、获取、重新检测 [AudioSettingsPaneView 134](../../macos/Sources/App/AudioSettingsPaneView.swift#L134) | 未检测、获取、重检、就绪 [SettingsWindow 5525](../../windows/SettingsWindow.cpp#L5525) | 输入输出 · [Audio-08](COMPONENTS.md#Audio-08) | [演](p0-evidence/app.js.txt#L349) 获取后直接模拟就绪，补安装与检测失败 |
| [A14 接管音量键](UI_INVENTORY.md#A14) | 开关、Option 使用系统音量、权限入口 [AudioSettingsPaneView 185](../../macos/Sources/App/AudioSettingsPaneView.swift#L185) | 开关、统一调节已接入音源的输出、保存错误 [SettingsWindow 5533](../../windows/SettingsWindow.cpp#L5533) | 输入输出、快捷键 · [Audio-08](COMPONENTS.md#Audio-08) | [原](p0-evidence/app.js.txt#L176) 偏好不能证明实体按键接管、权限和保存错误 |
| [A15 耳机断连保护](UI_INVENTORY.md#A15) | 触发时静音并提示防外放 [AudioMixerCoordinator 2067](../../macos/Sources/App/AudioMixerCoordinator.swift#L2067) | 自动静音与 HUD 通知 [AppState 11990](../../windows/AppState.cpp#L11990) | 音频状态、HUD · [Audio-09](COMPONENTS.md#Audio-09) | [演](p0-evidence/app.js.txt#L348) 场景按钮强制静音，验证耳机断连实际触发条件 |

<a id="S"></a>

## M7 · S 通用与维护

| 编号与基线 | macOS | Windows | 目标与主组件 | 原型与迁移核对重点 |
|---|---|---|---|---|
| [S01 系统权限引导](UI_INVENTORY.md#S01) | 辅助功能、本地网络、蓝牙，稍后设置、授权、重检和进入显示器设置 [OnboardingView 109](../../macos/Sources/App/OnboardingView.swift#L109) | — | 系统权限、独立引导 · [System-01](COMPONENTS.md#System-01) | [差](p0-evidence/app.js.txt#L352) 模拟授权，Mac 补稍后设置、授权、返回重检和正确权限名 |
| [S02 登录启动](UI_INVENTORY.md#S02) | 登录时启动、打开登录项、重检 [SettingsView 2368](../../macos/Sources/App/SettingsView.swift#L2368) | 开机自启、读取或变更失败提示 [SettingsWindow 5858](../../windows/SettingsWindow.cpp#L5858) | 启动与行为 · [System-02](COMPONENTS.md#System-02) | [演](p0-evidence/app.js.txt#L192) 仅开关，补登录项回读及自启失败 |
| [S03 Dock 可见性](UI_INVENTORY.md#S03) | 在 Dock 中显示应用图标 [SettingsView 2422](../../macos/Sources/App/SettingsView.swift#L2422) | — | 启动与行为 · [System-02](COMPONENTS.md#System-02) | [演](p0-evidence/app.js.txt#L192) 仅 Mac 模拟开关，核对 Dock 菜单和窗口重开 |
| [S04 亮度键与目标](UI_INVENTORY.md#S04) | 接管 F1 / F2，跟随鼠标、面板选中、固定显示器 [SettingsView 2458](../../macos/Sources/App/SettingsView.swift#L2458) | 跟随鼠标、面板选中、全部同步 [SettingsWindow 5913](../../windows/SettingsWindow.cpp#L5913) | 快捷键 · [System-03](COMPONENTS.md#System-03) | [差](p0-evidence/app.js.txt#L190) 固定主屏代替任选显示器，核对两端目标差异 |
| [S05 亮度快捷键录制](UI_INVENTORY.md#S05) | — | 亮度增减录制、清除、Esc 取消及注册失败 [SettingsWindow 5931](../../windows/SettingsWindow.cpp#L5931) | 快捷键 · [System-03](COMPONENTS.md#System-03) | [差](p0-evidence/app.js.txt#L331) 合并录制入口，Windows 需区分增加与减少、清除与注册失败 |
| [S06 亮度键长按熄屏](UI_INVENTORY.md#S06) | 亮度 1 时重新长按减亮，倒计时与按键唤醒 [BrightnessScreenOffStateMachine 3](../../macos/Sources/Core/BrightnessScreenOffStateMachine.swift#L3) | 对应按键状态机、倒计时与唤醒 [BrightnessScreenOff 169](../../windows/BrightnessScreenOff.h#L169) | 亮度 HUD、快捷键说明 · [Audio-09](COMPONENTS.md#Audio-09) | [原](p0-evidence/app.js.txt#L190) 仅文字提示，实测降至 1、再次长按 3 秒和唤醒至 10 |
| [S07 媒体键反馈](UI_INVENTORY.md#S07) | 音量、静音、亮度反馈及屏幕识别相关视图 [VolumeHUD 4](../../macos/Sources/App/VolumeHUD.swift#L4) | 按 DPI 绘制音量、静音等 HUD [VolumeHud 1146](../../windows/VolumeHud.cpp#L1146) | 系统反馈层 · [Audio-09](COMPONENTS.md#Audio-09) | [演](p0-evidence/app.js.txt#L229) 视口 HUD，补媒体键、分屏 DPI 和非激活验证 |
| [S08 版本与检查更新](UI_INVENTORY.md#S08) | 关于、当前版本、检查、最新或发现新版、日志 [SettingsView 2601](../../macos/Sources/App/SettingsView.swift#L2601) | 软件更新、当前版本、检查与更新日志 [SettingsWindow 6629](../../windows/SettingsWindow.cpp#L6629) | 关于 / 软件更新 · [System-04](COMPONENTS.md#System-04) | [演](p0-evidence/app.js.txt#L355) 模拟检查与取消，补发现新版本、失败和更新日志 |
| [S09 下载、校验及安装](UI_INVENTORY.md#S09) | 进度、取消、签名和完整性校验、覆盖重启 [SettingsView 2679](../../macos/Sources/App/SettingsView.swift#L2679) | 下载与取消、SHA-256 校验、启动静默安装 [SettingsWindow 6763](../../windows/SettingsWindow.cpp#L6763) | 关于 / 软件更新 · [System-04](COMPONENTS.md#System-04) | [原](p0-evidence/app.js.txt#L355) 无真实下载与安装，验证取消、完整性与覆盖恢复 |
| [S10 签名差异确认](UI_INVENTORY.md#S10) | 警告、继续更新或取消 [AppState 3006](../../macos/Sources/App/AppState.swift#L3006) | — | 系统确认框 · [System-04](COMPONENTS.md#System-04) | [原](p0-evidence/app.js.txt#L194) 缺签名差异分支，须验证拒绝后停止 |
| [S11 诊断日志](UI_INVENTORY.md#S11) | 用量、详细日志、打开目录、导出、清空 [SettingsView 2785](../../macos/Sources/App/SettingsView.swift#L2785) | 同类操作及导出结果 [SettingsWindow 5985](../../windows/SettingsWindow.cpp#L5985) | 关于 / 诊断 · [System-05](COMPONENTS.md#System-05) | [演](p0-evidence/app.js.txt#L195) 模拟导出和清空，补目录打开、脱敏与失败恢复 |

<a id="styles"></a>

## 63 个组件与 13 个主样式组

按主题规范反查组件目录。每个编号在本表只出现一次。此表是验收索引，原型的 CSS 类不能证明原生样式组已注册。通用基础组件与两个新增页面需独立验证，即使没有单独对应的旧功能行。

| 主组 | 数量 | 组件契约 | 首要检查 |
|---|---:|---|---|
| surface | 10 | [Base-01](COMPONENTS.md#Base-01)、[Base-03](COMPONENTS.md#Base-03)、[Shell-06](COMPONENTS.md#Shell-06)、[Shell-07](COMPONENTS.md#Shell-07)、[Display-06](COMPONENTS.md#Display-06)、[Peer-02](COMPONENTS.md#Peer-02)、[File-05](COMPONENTS.md#File-05)、[Audio-01](COMPONENTS.md#Audio-01)、[Audio-07](COMPONENTS.md#Audio-07)、[System-01](COMPONENTS.md#System-01) | 概览只读、卡片内容与选中状态可区分 |
| action | 3 | [Base-02](COMPONENTS.md#Base-02)、[Layout-04](COMPONENTS.md#Layout-04)、[Peer-04](COMPONENTS.md#Peer-04) | 按压不重复提交，危险操作保留确认 |
| choice | 6 | [Base-05](COMPONENTS.md#Base-05)、[Display-01](COMPONENTS.md#Display-01)、[Display-03](COMPONENTS.md#Display-03)、[Display-04](COMPONENTS.md#Display-04)、[Audio-02](COMPONENTS.md#Audio-02)、[System-03](COMPONENTS.md#System-03) | 高对比下可辨选中、焦点和禁用 |
| toggle | 2 | [Base-04](COMPONENTS.md#Base-04)、[File-01](COMPONENTS.md#File-01) | 同一开关多处同步，真实回报失败可恢复 |
| range | 4 | [Base-06](COMPONENTS.md#Base-06)、[Display-02](COMPONENTS.md#Display-02)、[Audio-03](COMPONENTS.md#Audio-03)、[Audio-06](COMPONENTS.md#Audio-06) | 验证滑杆与转盘的量程、拖动、滚轮和键盘 |
| field | 4 | [Base-07](COMPONENTS.md#Base-07)、[Base-08](COMPONENTS.md#Base-08)、[Display-10](COMPONENTS.md#Display-10)、[Peer-05](COMPONENTS.md#Peer-05) | 组合输入、快捷键取消与冲突不丢草稿 |
| status | 9 | [Base-09](COMPONENTS.md#Base-09)、[Base-10](COMPONENTS.md#Base-10)、[Display-05](COMPONENTS.md#Display-05)、[Display-09](COMPONENTS.md#Display-09)、[Display-11](COMPONENTS.md#Display-11)、[Peer-03](COMPONENTS.md#Peer-03)、[Peer-06](COMPONENTS.md#Peer-06)、[File-02](COMPONENTS.md#File-02)、[Audio-08](COMPONENTS.md#Audio-08) | 状态文字和图形并存，原因可读且有恢复入口 |
| progress | 3 | [Base-11](COMPONENTS.md#Base-11)、[File-06](COMPONENTS.md#File-06)、[System-04](COMPONENTS.md#System-04) | 未知总量、并行任务、取消中和终态不混淆 |
| native | 2 | [Base-12](COMPONENTS.md#Base-12)、[Shell-01](COMPONENTS.md#Shell-01) | 系统图标、授权与文件选取器保持平台行为 |
| chrome | 4 | [Shell-02](COMPONENTS.md#Shell-02)、[Shell-03](COMPONENTS.md#Shell-03)、[Shell-04](COMPONENTS.md#Shell-04)、[Shell-05](COMPONENTS.md#Shell-05) | 路由、返回来源、混合 DPI 和窗口焦点 |
| form | 7 | [Display-07](COMPONENTS.md#Display-07)、[Display-08](COMPONENTS.md#Display-08)、[Layout-02](COMPONENTS.md#Layout-02)、[Peer-01](COMPONENTS.md#Peer-01)、[File-03](COMPONENTS.md#File-03)、[System-02](COMPONENTS.md#System-02)、[System-05](COMPONENTS.md#System-05) | 地址、配对、权限及目录变更按真实结果确认 |
| diagram | 5 | [Layout-01](COMPONENTS.md#Layout-01)、[Layout-05](COMPONENTS.md#Layout-05)、[File-04](COMPONENTS.md#File-04)、[Audio-04](COMPONENTS.md#Audio-04)、[Audio-05](COMPONENTS.md#Audio-05) | 画布、接缝和矩阵命中区域不随主题漂移 |
| overlay | 4 | [Layout-03](COMPONENTS.md#Layout-03)、[Peer-07](COMPONENTS.md#Peer-07)、[File-07](COMPONENTS.md#File-07)、[Audio-09](COMPONENTS.md#Audio-09) | 非激活、穿透、所属屏幕和退出清理 |
